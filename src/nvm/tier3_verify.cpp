#include "tier3.hpp"
#include "heap.hpp"
#include "tier3_frame_liveness.hpp"

#include "lift/evaluate.hpp"
#include "tier3_bounds.hpp"
#include "tier3_kernels.hpp"
#include "tier3_passes.hpp"
#include "util/int128.hpp"

#include <algorithm>
#include <bit>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <tuple>
#include <utility>

namespace neura::nvm::tier3::detail {

// Values flow into phis from their operands. All that reaches a phi from
// outside may pass through one value on the way: the phi then carries that
// value. Seen as a graph whose root leads to every value that is no phi, those
// are the dominators of the phi, and the one next to the root carries itself.
// Inlining leaves such phis: a caller's value goes round the loops of a callee
// through a phi at each header and at the blocks where paths join.
//
// Why a phi p holds the present value of the w it carries wherever p is used:
// every way into the phis between them takes w, so w dominates p, and they
// stand in different blocks, since the first arrival at a block cannot take a
// value the block defines. Were w defined again and p then used without p in
// between, a path that reaches w without p (p does not dominate w) would reach
// that use without p, which p dominates. So each use of p, and of the phis p
// takes from, comes after a definition of its own that is later than the last
// of w.
std::vector<std::uint32_t> carried_values(const Function& f) {
    const auto count = static_cast<std::uint32_t>(f.insts.size());
    const auto root = count;
    const auto operands = [&](std::uint32_t phi) {
        return std::span(f.extras).subspan(f.insts[phi].extra, f.insts[phi].count);
    };
    std::vector<bool> phi(std::size_t{count} + 1);
    for (const auto& block : f.blocks) {
        for (const auto id : block.insts) phi[id] = f.insts[id].op == Op::Phi;
    }
    // The phis each value flows into; the root's are the values that are no
    // phi. An operand that names nothing, which another rule reports, counts
    // as the root.
    std::vector<std::vector<std::uint32_t>> into(std::size_t{count} + 1);
    for (std::uint32_t id = 0; id < count; ++id) {
        if (!phi[id]) continue;
        for (const auto named : operands(id)) {
            const auto operand = std::min(named, root);
            if (operand != root && !phi[operand] && into[operand].empty()) into[root].push_back(operand);
            into[operand].push_back(id);
        }
    }
    // Numbers in postorder: a dominator has a higher one than what it dominates.
    std::vector<std::uint32_t> number(std::size_t{count} + 1, none);
    std::vector<std::uint32_t> order;
    std::vector<bool> seen(std::size_t{count} + 1);
    std::vector<std::pair<std::uint32_t, std::size_t>> path{{root, 0}};
    seen[root] = true;
    while (!path.empty()) {
        const auto at = path.back().first;
        if (path.back().second < into[at].size()) {
            const auto next = into[at][path.back().second++];
            if (seen[next]) continue;
            seen[next] = true;
            path.emplace_back(next, 0);
            continue;
        }
        number[at] = static_cast<std::uint32_t>(order.size());
        order.push_back(at);
        path.pop_back();
    }
    std::vector<std::uint32_t> above(std::size_t{count} + 1, none);
    above[root] = root;
    for (const auto id : into[root]) {
        if (!phi[id]) above[id] = root;
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (auto at = order.rbegin(); at != order.rend(); ++at) {
            if (!phi[*at]) continue;
            auto meet = none;
            for (const auto named : operands(*at)) {
                auto operand = std::min(named, root);
                if (above[operand] == none) continue;  // not reached so far, or never
                if (meet == none) meet = operand;
                while (meet != operand) {
                    while (number[meet] < number[operand]) meet = above[meet];
                    while (number[operand] < number[meet]) operand = above[operand];
                }
            }
            if (above[*at] == meet) continue;
            above[*at] = meet;
            changed = true;
        }
    }
    // A phi that nothing enters from outside stands for itself.
    std::vector<std::uint32_t> value(count);
    std::iota(value.begin(), value.end(), 0U);
    for (auto at = order.rbegin(); at != order.rend(); ++at) {
        if (*at != root && above[*at] != root) value[*at] = value[above[*at]];
    }
    return value;
}

} // namespace neura::nvm::tier3::detail

namespace neura::nvm::tier3 {
namespace {

bool has_value(Op op) {
    switch (op) {
    case Op::Const:
    case Op::RunConst:
    case Op::HostReady:
    case Op::EntryLoad:
    case Op::EntryFlag:
    case Op::EntryCounter:
    case Op::Phi:
    case Op::Lift:
    case Op::Mask:
    case Op::Gather:
    case Op::CounterAdd:
    case Op::Helper:
    case Op::Call:
    case Op::Canon:
    case Op::Sqrt:
    case Op::Lookup:
    case Op::TestKind:
    case Op::LoadTag:
    case Op::LoadField:
    case Op::LoadLength:
    case Op::LoadData:
    case Op::LoadStorage:
    case Op::LoadElement:
    case Op::LoadVersion:
    case Op::LoadGlobal:
    case Op::Select:
    case Op::ResultWord:
    case Op::AllocObject:
    case Op::TextEqual:
    case Op::TextKernel:
    case Op::PureKernel:
    case Op::TextRun:
    case Op::RunCounter:
    case Op::RunByte:
    case Op::FastOp:
    case Op::LoopBound: return true;
    default: return false;
    }
}

// What a frame continuation needs, found by walking the image forward from it
// one slot at a time. The pass that omits slots (prune_dead_frame_slots) has
// its own analysis, FrameLiveness; nothing here uses it, so that an error
// there does not hide itself.
class FrameReads {
public:
    explicit FrameReads(const nvr::Image& image) : image_(image), observes_(image.functions.size(), Known::Unknown) {}

    // Whether the run can read `slot` of `function` from `block` on before it
    // writes it. True of everything but a scalar: a collection reads references.
    bool needs(std::uint32_t function, std::uint32_t block, std::uint32_t slot) {
        const auto [it, added] = needed_.try_emplace({function, block, slot}, true);
        if (added) it->second = walk(function, block, slot);
        return it->second;
    }

    // Whether anything can read the frame while the run is in `exit`, after
    // the step's assignments and before the resume block.
    bool observed(const nvr::Exit& exit) {
        if (exit.poll) return true;
        if (exit.kind == nvr::ExitKind::State) return false;
        return exit.kind != nvr::ExitKind::Call || callee_observes(exit.target);
    }

    // Whether `function` or anything it calls can stop where a frame is read:
    // at a poll or a scheduler step. A host request reads no frame in a run
    // that has sparse frames.
    bool callee_observes(std::uint32_t function) {
        if (function >= image_.functions.size()) return true;
        auto& known = observes_[function];
        if (known != Known::Unknown) return known == Known::Observes;
        std::vector<std::uint8_t> seen(image_.functions.size(), 0);
        std::vector<std::uint32_t> work{function};
        known = Known::Quiet;
        while (!work.empty() && known == Known::Quiet) {
            const auto callee = work.back();
            work.pop_back();
            if (callee >= image_.functions.size()) {
                known = Known::Observes;
                break;
            }
            if (std::exchange(seen[callee], std::uint8_t{1}) != 0) continue;
            for (const auto& block : image_.functions[callee].blocks) {
                for (const auto& exit : block.exits) {
                    if (exit.poll || exit.kind == nvr::ExitKind::Scheduler) {
                        known = Known::Observes;
                    }
                    if (exit.kind == nvr::ExitKind::Call) work.push_back(exit.target);
                }
            }
        }
        return known == Known::Observes;
    }

private:
    enum class Known : std::uint8_t { Unknown, Quiet, Observes };

    static bool scalar(nvr::TypeKind kind) {
        return kind == nvr::TypeKind::Bool || kind == nvr::TypeKind::Unsigned || kind == nvr::TypeKind::Signed ||
               kind == nvr::TypeKind::Float || kind == nvr::TypeKind::BFloat;
    }

    bool walk(std::uint32_t function, std::uint32_t start, std::uint32_t slot) {
        if (function >= image_.functions.size()) return true;
        const auto& body = image_.functions[function];
        if (slot >= body.frame_types.size() || body.frame_types[slot] >= image_.types.size() ||
            !scalar(image_.types[body.frame_types[slot]].kind)) {
            return true;
        }
        const auto reads = [&](const nvr::Value& value) { return value.kind == nvr::ValueKind::Slot && value.index == slot; };
        std::vector<std::uint8_t> seen(body.blocks.size(), 0);
        std::vector<std::uint32_t> work{start};
        while (!work.empty()) {
            const auto b = work.back();
            work.pop_back();
            if (b >= body.blocks.size()) return true;
            if (std::exchange(seen[b], std::uint8_t{1}) != 0) continue;
            if (std::ranges::any_of(body.blocks[b].inputs, reads)) return true;
            for (const auto& exit : body.blocks[b].exits) {
                if (std::ranges::any_of(exit.arguments, reads)) return true;
                bool assigned = false;
                for (const auto& assignment : exit.assignments) {
                    if (reads(assignment.value)) return true;
                    assigned = assigned || assignment.slot == slot;
                }
                if (assigned || exit.kind == nvr::ExitKind::Return || exit.kind == nvr::ExitKind::Trap ||
                    exit.kind == nvr::ExitKind::MessageTrap) {
                    continue;
                }
                if (exit.kind == nvr::ExitKind::Continue && !exit.poll) {
                    work.push_back(exit.resume);
                    continue;
                }
                if (exit.kind == nvr::ExitKind::Host && !exit.poll) {
                    // Each way on writes its own word: the answer or the error.
                    if (slot != exit.result_slot) work.push_back(exit.resume);
                    if (slot != exit.error_slot) work.push_back(exit.error_resume);
                    continue;
                }
                if (observed(exit)) return true;
                const auto words = exit.kind == nvr::ExitKind::Call ? 1 + image_.functions[exit.target].more_results.size() : 1;
                const bool result = exit.result_slot != nvr::absent && slot >= exit.result_slot && slot - exit.result_slot < words;
                if (!result) work.push_back(exit.resume);
            }
        }
        return false;
    }

    const nvr::Image& image_;
    std::vector<Known> observes_;
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>, bool> needed_;
};

// An allocation or append with a fast path: a helper on its slow path.
bool fast_path(Op op) { return op == Op::AllocObject || op == Op::Append || op == Op::FastOp; }

// An op that writes the frame of its state and goes on at the resume block of
// its exit once the reference operation, or the callee, has run. The pass that
// omits slots has its own list (resumes_after_exit).
bool goes_on_after_exit(const Inst& in) { return fast_path(in.op) || in.op == Op::Call || in.op == Op::Helper; }

// A check of the heap (each names a state and may deoptimize).
bool heap_check(Op op) {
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

// A write of the heap or the globals.
bool heap_write(Op op) {
    return op == Op::StoreField || op == Op::StoreElement || op == Op::StoreGlobal || op == Op::Widen || fast_path(op);
}

bool terminator(Op op) {
    switch (op) {
    case Op::Jump:
    case Op::Branch:
    case Op::Switch:
    case Op::Dispatch:
    case Op::Leave:
    case Op::Deopt:
    case Op::Return: return true;
    default: return false;
    }
}

bool needs_state(const Inst& in) {
    switch (in.op) {
    case Op::Budget:
    case Op::TextKernel:
    case Op::PureKernel:
    case Op::SwitchCheck:
    case Op::Guard:
    case Op::StateCall:
    case Op::WriteBack:
    case Op::Helper:
    case Op::Call:
    case Op::Return:
    case Op::FrameEnter:
    case Op::Deopt: return true;
    case Op::Lift: return (in.flags & Checked) != 0;
    default: return heap_check(in.op) || fast_path(in.op);
    }
}

// An op that changes state outside the SSA values.
bool effect(const Inst& in) {
    if (heap_write(in.op) || in.op == Op::TextRun) return true;
    switch (in.op) {
    case Op::StateCall: return (in.flags & CheckReference) == 0;
    case Op::WriteBack:
    case Op::Helper:
    case Op::Call:
    case Op::Return:
    case Op::Leave:
    case Op::FrameEnter:
    case Op::FrameLeave:
    case Op::Deopt: return true;
    default: return false;
    }
}

// An op after which no check of the same image block may run (V5): the ones
// that change what tier 1 would re-run. A TextRun is none: the states after it
// are of a later arrival at its block (V15).
bool commits(const Inst& in) {
    if (heap_write(in.op)) return true;
    switch (in.op) {
    case Op::StateCall: return (in.flags & CheckReference) == 0;
    case Op::WriteBack:
    case Op::Helper:
    case Op::FrameEnter:
    case Op::FrameLeave:
    case Op::Call: return true;
    default: return false;
    }
}

bool safepoint(const Inst& in) {
    return in.op == Op::Helper || in.op == Op::Call || in.op == Op::StateCall || fast_path(in.op);
}

const char* name_of(Op op) {
    static const char* names[] = {"const",     "runconst", "entryload", "entryflag", "entrycounter", "phi",
                                  "lift",      "mask",     "gather",    "counteradd", "budget",     "switchcheck",
                                  "guard",     "statecall", "writeback", "helper",    "call",         "return",
                                  "jump",      "branch",   "switch",    "dispatch",  "leave",        "deopt",
                                  "checknotnil", "lookup", "checkkind", "checkinit", "checkindex", "checkglobalinit",
                                  "testkind",  "loadtag",  "loadfield", "loadlength", "loaddata",   "loadstorage",
                                  "loadelement", "loadversion", "loadglobal", "select", "storefield", "storeelement",
                                  "storeglobal", "widen", "allocobject", "append", "canon",     "sqrt",
                                  "resultword", "textequal", "textkernel", "purekernel", "fastop", "loopbound", "budgetheld",
                                  "hostready", "frameenter", "frameleave", "textrun", "runcounter", "runbyte"};
    static_assert(sizeof(names) / sizeof(names[0]) == static_cast<std::size_t>(Op::RunByte) + 1);
    return names[static_cast<int>(op)];
}

std::string type_name(ValueType type) {
    switch (type.type) {
    case Type::Int: return "i" + std::to_string(type.width);
    case Type::F32: return "f32";
    case Type::F64: return "f64";
    case Type::Ref: return "ref";
    case Type::Ptr: return "ptr";
    case Type::None: return "none";
    }
    return "?";
}

// Sets of small numbers, as words of bits.
std::size_t words_for(std::size_t bits) { return (bits + 63) / 64; }

void set_bit(std::span<std::uint64_t> set, std::size_t i) { set[i / 64] |= std::uint64_t{1} << (i % 64); }

void clear_bit(std::span<std::uint64_t> set, std::size_t i) { set[i / 64] &= ~(std::uint64_t{1} << (i % 64)); }

bool test_bit(std::span<const std::uint64_t> set, std::size_t i) { return ((set[i / 64] >> (i % 64)) & 1U) != 0; }

void add_bits(std::span<std::uint64_t> set, std::span<const std::uint64_t> more) {
    for (std::size_t w = 0; w < set.size(); ++w) set[w] |= more[w];
}

class Verifier {
public:
    Verifier(const nvr::Image& image, const Function& function) : image_(image), f_(function) {}

    std::vector<std::string> run() {
        if (!structure()) return violations_;
        dominators();
        frame_writes();
        ssa();
        types();
        states();
        entry_flags();
        order();
        commit_rule();
        pointers();
        roots();
        budgets();
        chunks();
        floats();
        guards();
        entry_states();
        regions();
        entries();
        frame_cells();
        text_runs();
        pure_kernels();
        return violations_;
    }

    // The rules on guards alone, V10 and V19.
    bool guards_hold() {
        if (!structure()) return false;
        dominators();
        guards();
        return violations_.empty();
    }

private:
    void fail(const std::string& rule, const std::string& text) { violations_.push_back(rule + ": " + text); }

    std::string at(std::uint32_t id) const {
        std::ostringstream out;
        out << "%" << id << " (" << name_of(f_.insts[id].op) << ") in block " << block_of_[id];
        return out.str();
    }

    // Calls `visit` with each value an op reads.
    template <typename Visit>
    void each_use(const Inst& in, Visit&& visit) const {
        for (const auto operand : in.operands) {
            if (operand != none) visit(operand);
        }
        if (in.op == Op::Gather) {
            for (std::uint32_t i = 0; i < in.count; i += 2) visit(f_.extras[in.extra + i]);
        } else if (in.op == Op::Phi || in.op == Op::StateCall || in.op == Op::Helper || in.op == Op::Call || fast_path(in.op) ||
                   in.op == Op::Select || in.op == Op::TextRun || in.op == Op::PureKernel || in.op == Op::Return) {
            for (std::uint32_t i = 0; i < in.count; ++i) visit(f_.extras[in.extra + i]);
        }
    }

    // Blocks and instructions are well formed enough to analyse.
    bool structure() {
        const auto n = f_.insts.size();
        block_of_.assign(n, none);
        position_.assign(n, 0);
        bool good = true;
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            const auto& block = f_.blocks[b];
            for (std::uint32_t i = 0; i < block.insts.size(); ++i) {
                const auto id = block.insts[i];
                if (id >= n) {
                    fail("V1", "block " + std::to_string(b) + " names an instruction that does not exist");
                    return false;
                }
                if (block_of_[id] != none) {
                    fail("V1", "instruction " + std::to_string(id) + " is in two places");
                    good = false;
                }
                block_of_[id] = b;
                position_[id] = i;
            }
            if (block.insts.empty() || !terminator(f_.insts[block.insts.back()].op)) {
                fail("V1", "block " + std::to_string(b) + " does not end in a terminator");
                good = false;
                continue;
            }
            for (std::uint32_t i = 0; i + 1 < block.insts.size(); ++i) {
                if (terminator(f_.insts[block.insts[i]].op)) {
                    fail("V1", "block " + std::to_string(b) + " has a terminator before its end");
                    good = false;
                }
            }
            bool phis_done = false;
            for (const auto id : block.insts) {
                if (f_.insts[id].op != Op::Phi) phis_done = true;
                else if (phis_done) {
                    fail("V1", "block " + std::to_string(b) + " has a phi after another instruction");
                    good = false;
                }
            }
            const auto& last = f_.insts[block.insts.back()];
            std::size_t expected = block.succs.size();
            switch (last.op) {
            case Op::Jump: expected = 1; break;
            case Op::Branch: expected = 2; break;
            case Op::Switch: expected = last.imm; break;
            case Op::Dispatch:
                expected = last.imm < f_.dispatch_tables.size() ? block.succs.size() : 0;
                if (last.imm >= f_.dispatch_tables.size()) {
                    fail("V1", "block " + std::to_string(b) + " dispatches on a table that does not exist");
                    good = false;
                }
                break;
            default: expected = 0; break;
            }
            if (block.succs.size() != expected) {
                fail("V1", "block " + std::to_string(b) + " has " + std::to_string(block.succs.size()) +
                               " successors, its terminator takes " + std::to_string(expected));
                good = false;
            }
            for (const auto s : block.succs) {
                if (s >= f_.blocks.size()) {
                    fail("V1", "block " + std::to_string(b) + " has a successor that does not exist");
                    return false;
                }
            }
        }
        // preds mirror succs.
        std::vector<std::uint32_t> counted(f_.blocks.size(), 0);
        for (const auto& block : f_.blocks) {
            for (const auto s : block.succs) ++counted[s];
        }
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            if (counted[b] != f_.blocks[b].preds.size()) {
                fail("V1", "block " + std::to_string(b) + " has predecessors that do not match the successor lists");
                good = false;
            }
        }
        for (std::uint32_t e = 0; e < f_.entries.size(); ++e) {
            if (f_.entries[e].ir_block >= f_.blocks.size()) {
                fail("V1", "entry " + std::to_string(e) + " names a block that does not exist");
                good = false;
            }
        }
        for (std::uint32_t id = 0; id < n; ++id) {
            if (f_.insts[id].count != 0 &&
                std::uint64_t{f_.insts[id].extra} + f_.insts[id].count > f_.extras.size()) {
                fail("V1", "instruction " + std::to_string(id) + " has operands outside the operand table");
                return false;
            }
        }
        for (std::uint32_t id = 0; id < n; ++id) {
            // An instruction in no block is dead: it reads nothing.
            if (block_of_[id] == none) continue;
            bool defined = true;
            each_use(f_.insts[id], [&](std::uint32_t v) { defined = defined && v < n && block_of_[v] != none; });
            if (!defined) {
                fail("V1", "instruction " + std::to_string(id) + " reads a value that is not defined");
                return false;
            }
        }
        return good;
    }

    // --- Dominators, with every entry block a root ------------------------------

    void dominators() {
        const auto n = static_cast<std::uint32_t>(f_.blocks.size());
        root_ = n;
        std::vector<std::uint32_t> roots;
        std::vector<std::uint8_t> entered(n, 0);
        for (const auto& entry : f_.entries) {
            roots.push_back(entry.ir_block);
            entered[entry.ir_block] = 1;
        }
        // Reverse postorder from the virtual root.
        std::vector<std::uint8_t> seen(n + 1, 0);
        std::vector<std::pair<std::uint32_t, std::size_t>> stack{{root_, 0}};
        seen[root_] = 1;
        while (!stack.empty()) {
            auto& [b, next] = stack.back();
            const auto& succs = b == root_ ? roots : f_.blocks[b].succs;
            if (next == succs.size()) {
                order_.push_back(b);
                stack.pop_back();
                continue;
            }
            const auto s = succs[next++];
            if (!seen[s]) {
                seen[s] = 1;
                stack.emplace_back(s, 0);
            }
        }
        std::reverse(order_.begin(), order_.end());
        number_.assign(n + 1, none);
        for (std::uint32_t i = 0; i < order_.size(); ++i) number_[order_[i]] = i;
        std::vector<std::uint32_t> idom(n + 1, none);
        idom[root_] = root_;
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto b : order_) {
                if (b == root_) continue;
                std::uint32_t chosen = none;
                const auto join = [&](std::uint32_t p) {
                    if (number_[p] == none || idom[p] == none) return;
                    if (chosen == none) {
                        chosen = p;
                        return;
                    }
                    auto x = p;
                    auto y = chosen;
                    while (x != y) {
                        while (number_[x] > number_[y]) x = idom[x];
                        while (number_[y] > number_[x]) y = idom[y];
                    }
                    chosen = x;
                };
                for (const auto p : f_.blocks[b].preds) join(p);
                if (entered[b]) join(root_);
                if (chosen != idom[b]) {
                    idom[b] = chosen;
                    changed = true;
                }
            }
        }
        // Each block's place in a preorder of the dominator tree and the size
        // of its subtree: a block dominates the ones in its subtree. A
        // dominator comes before the blocks it dominates in reverse postorder.
        std::vector<std::uint32_t> next(n + 1, 0);
        subtree_.assign(n + 1, 0);
        preorder_.assign(n + 1, 0);
        const auto parent = [&](std::uint32_t b) { return idom[b] == none ? root_ : idom[b]; };
        for (auto i = order_.size(); i-- > 0;) {
            const auto b = order_[i];
            ++subtree_[b];
            if (b != root_) subtree_[parent(b)] += subtree_[b];
        }
        next[root_] = 1;
        for (const auto b : order_) {
            if (b == root_) continue;
            auto& place = next[parent(b)];
            preorder_[b] = place;
            next[b] = place + 1;
            place += subtree_[b];
        }
    }

    bool reachable(std::uint32_t b) const { return number_[b] != none; }

    // Block `a` dominates block `b` (every path from an entry to b passes a).
    bool dominates(std::uint32_t a, std::uint32_t b) const {
        return reachable(a) && reachable(b) && preorder_[b] - preorder_[a] < subtree_[a];
    }

    // The value `v` is defined before the instruction at (block, position).
    bool available(std::uint32_t v, std::uint32_t block, std::size_t position) const {
        const auto def_block = block_of_[v];
        if (def_block == block) return position_[v] < position;
        return dominates(def_block, block);
    }

    void ssa() {
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            if (!reachable(b)) continue;
            const auto& block = f_.blocks[b];
            for (std::uint32_t i = 0; i < block.insts.size(); ++i) {
                const auto id = block.insts[i];
                const auto& in = f_.insts[id];
                if (in.op == Op::Phi) {
                    if (in.count != block.preds.size()) {
                        fail("V1", at(id) + " has " + std::to_string(in.count) + " operands for " +
                                       std::to_string(block.preds.size()) + " predecessors");
                        continue;
                    }
                    for (std::uint32_t j = 0; j < in.count; ++j) {
                        const auto v = f_.extras[in.extra + j];
                        const auto pred = block.preds[j];
                        if (!reachable(pred)) continue;
                        const bool ok = block_of_[v] == pred || dominates(block_of_[v], pred);
                        if (!ok) fail("V1", at(id) + " takes " + std::to_string(v) + ", which does not dominate predecessor " + std::to_string(pred));
                    }
                    continue;
                }
                each_use(in, [&](std::uint32_t v) {
                    if (!available(v, b, i)) fail("V1", at(id) + " reads " + std::to_string(v) + " before it is defined");
                });
            }
        }
    }

    // --- Types ------------------------------------------------------------------

    static bool bits(ValueType type) {
        return type.type == Type::Int || type.type == Type::Ref || type.type == Type::F32 || type.type == Type::F64;
    }

    static bool well_formed(ValueType type) {
        switch (type.type) {
        case Type::Int: return type.width >= 1 && type.width <= 64;
        case Type::Ref: return type.width == 64;
        case Type::F32: return type.width == 32;
        case Type::F64: return type.width == 64;
        case Type::Ptr:
        case Type::None: return true;
        }
        return false;
    }

    // The Helper of a host request served in place.
    bool host_request(const Inst& in) const {
        return in.op == Op::Helper && in.aux < f_.exits.size() && f_.exits[in.aux]->kind == nvr::ExitKind::Host;
    }

    // An object allocated with its fields: all of them, in order, scalars of
    // the layout's types, for it marks every field as initialized and tells
    // the collector of no reference.
    void object_fields(std::uint32_t id, const Inst& in) {
        if (f_.exits[in.aux]->immediate >= image_.layouts.size()) return;
        const auto& fields = image_.layouts[f_.exits[in.aux]->immediate].fields;
        if (in.count != in.imm || in.count != fields.size() || in.count > 31) {
            fail("V2", at(id) + " does not give every field a value");
            return;
        }
        for (std::uint32_t i = 0; i < in.count; ++i) {
            const auto v = f_.extras[in.extra + i];
            const auto& type = image_.types[fields[i]];
            if (type.kind != nvr::TypeKind::Signed && type.kind != nvr::TypeKind::Unsigned) {
                fail("V2", at(id) + " gives field " + std::to_string(i) + ", which is no integer, a value");
            } else if (v != none && (f_.insts[v].type.type != Type::Int || f_.insts[v].type.width > type.width)) {
                fail("V2", at(id) + " gives field " + std::to_string(i) + " a " + type_name(f_.insts[v].type));
            }
        }
    }

    // A direct kernel call that leaves words for ResultWord.
    static bool outcome_call(const Inst& in) {
        return in.op == Op::PureKernel && in.imm < kernels::kKernelCount && detail::kernel_outcome(kernels::kKernels[in.imm]);
    }

    // The first op with an effect between two ops of one block, or none; `to`
    // itself when it does not follow `from`.
    std::uint32_t effect_between(std::uint32_t from, std::uint32_t to) const {
        if (block_of_[from] == none) return none;
        if (block_of_[to] != block_of_[from] || position_[to] < position_[from]) return to;
        const auto& insts = f_.blocks[block_of_[from]].insts;
        for (auto k = position_[from] + 1; k < position_[to]; ++k) {
            if (effect(f_.insts[insts[k]]) || outcome_call(f_.insts[insts[k]])) return insts[k];
        }
        return none;
    }

    void types() {
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (block_of_[id] == none || !reachable(block_of_[id])) continue;
            if (heap_write(in.op) &&
                !(fast_path(in.op) ? inline_insertions(f_.variant) : inline_overwrites(f_.variant))) {
                fail("V2", at(id) + " bypasses the variant's required state helper");
            }
            if (!well_formed(in.type)) fail("V2", at(id) + " has a malformed type " + type_name(in.type));
            if (has_value(in.op) && in.type.type == Type::None) fail("V2", at(id) + " has no result type");
            const auto operand_bits = [&](std::uint32_t v, const char* role) {
                if (v == none || v >= f_.insts.size()) return;
                if (!bits(f_.insts[v].type)) {
                    fail("V2", at(id) + " takes " + type_name(f_.insts[v].type) + " as " + role);
                }
            };
            const auto pointer = [&](std::uint32_t v, const char* role) {
                if (v == none || v >= f_.insts.size() || f_.insts[v].type.type != Type::Ptr) {
                    fail("V2", at(id) + " takes " + (v == none || v >= f_.insts.size() ? std::string("nothing") : type_name(f_.insts[v].type)) +
                                   " as " + role + ", not a pointer");
                }
            };
            const auto integer_operand = [&](std::uint32_t v, const char* role) {
                if (v == none || v >= f_.insts.size() || f_.insts[v].type.type != Type::Int) {
                    fail("V2", at(id) + " takes " + role + " that is not an integer");
                }
            };
            switch (in.op) {
            case Op::Lift: {
                operand_bits(in.operands[0], "its first operand");
                operand_bits(in.operands[1], "its second operand");
                break;
            }
            case Op::Mask:
                operand_bits(in.operands[0], "its operand");
                if (in.imm == 0 || in.imm > 64) fail("V2", at(id) + " masks to " + std::to_string(in.imm) + " bits");
                break;
            case Op::Canon:
            case Op::Sqrt:
                operand_bits(in.operands[0], "its operand");
                if (in.type.type != Type::F64 && (in.op == Op::Sqrt || in.type.type != Type::F32)) {
                    fail("V2", at(id) + " has the type " + type_name(in.type) + ", not a float");
                }
                break;
            case Op::Gather:
                for (std::uint32_t i = 0; i < in.count; i += 2) operand_bits(f_.extras[in.extra + i], "a lane source");
                break;
            case Op::Return:
                for (std::uint32_t j = 0; j < in.count; ++j) operand_bits(f_.extras[in.extra + j], "a result word");
                if (in.count + 1 > Context::max_result_words) fail("V2", at(id) + " returns too many words");
                break;
            case Op::ResultWord:
                // Word `imm` of the call it follows: the Call is its operand,
                // or the Helper of a host request.
                if (in.operands[0] >= f_.insts.size() ||
                    (f_.insts[in.operands[0]].op != Op::Call && !host_request(f_.insts[in.operands[0]]) &&
                     !outcome_call(f_.insts[in.operands[0]]))) {
                    fail("V2", at(id) + " is not the word of a call");
                } else if (block_of_[in.operands[0]] != block_of_[id]) {
                    fail("V2", at(id) + " is not in the block of its call");
                } else if (const auto between = effect_between(in.operands[0], id); between != none) {
                    // Another call, request or return writes the same words.
                    fail("V2", at(id) + " is behind " + at(between) + ", which may write the words of its call");
                } else if (host_request(f_.insts[in.operands[0]]) && (in.imm == 0 || in.imm > 2)) {
                    fail("V2", at(id) + " names word " + std::to_string(in.imm) + " of a host request");
                } else if (outcome_call(f_.insts[in.operands[0]]) && (in.imm == 0 || in.imm > detail::outcome_words)) {
                    fail("V2", at(id) + " names word " + std::to_string(in.imm) + " of a kernel's outcome");
                } else if (in.imm == 0 || in.imm >= Context::max_result_words) {
                    fail("V2", at(id) + " names word " + std::to_string(in.imm));
                }
                break;
            case Op::HostReady:
                if (in.type != ValueType{Type::Int, 1}) fail("V2", at(id) + " is not one bit");
                if (in.imm >= image_.imports.size()) fail("V2", at(id) + " names import " + std::to_string(in.imm));
                break;
            case Op::Branch:
            case Op::Switch:
            case Op::Dispatch:
            case Op::SwitchCheck:
            case Op::Guard:
                if (in.operands[0] == none || f_.insts[in.operands[0]].type.type != Type::Int) {
                    fail("V2", at(id) + " selects on a value that is not an integer");
                }
                break;
            case Op::CounterAdd:
            case Op::Budget:
            case Op::BudgetHeld:
            case Op::LoopBound:
            case Op::Leave:
            case Op::Deopt:
                if (in.operands[0] == none || f_.insts[in.operands[0]].type.type != Type::Int ||
                    f_.insts[in.operands[0]].type.width != 64) {
                    fail("V2", at(id) + " takes a counter that is not a 64-bit integer");
                }
                break;
            case Op::Phi:
                for (std::uint32_t j = 0; j < in.count; ++j) {
                    const auto v = f_.extras[in.extra + j];
                    if (v >= f_.insts.size()) continue;
                    const auto operand = f_.insts[v].type;
                    const bool both_bits = bits(in.type) && bits(operand);
                    const bool both_pointers = in.type.type == Type::Ptr && operand.type == Type::Ptr;
                    if (!both_bits && !both_pointers) {
                        fail("V2", at(id) + " joins " + type_name(operand) + " into " + type_name(in.type));
                    }
                }
                break;
            case Op::CheckNotNil:
            case Op::Lookup:
            case Op::StoreGlobal:
                operand_bits(in.operands[0], "a handle or value");
                break;
            case Op::Widen:
                for (unsigned j = 0; j < 3; ++j) operand_bits(in.operands[j], "an operand");
                break;
            case Op::CheckKind:
            case Op::TestKind:
                pointer(in.operands[0], "its entry");
                if (in.imm >= f_.type_tests.size()) fail("V2", at(id) + " names a type test that does not exist");
                break;
            case Op::CheckInit:
            case Op::LoadTag:
            case Op::LoadField:
            case Op::LoadLength:
            case Op::LoadData:
            case Op::LoadStorage:
            case Op::LoadVersion:
                pointer(in.operands[0], "its entry");
                break;
            case Op::StoreField:
                pointer(in.operands[0], "its entry");
                operand_bits(in.operands[1], "the value");
                break;
            case Op::CheckIndex:
                integer_operand(in.operands[0], "the index");
                integer_operand(in.operands[1], "the length");
                break;
            case Op::LoadElement:
            case Op::StoreElement:
                pointer(in.operands[0], "its data");
                integer_operand(in.operands[1], "the index");
                integer_operand(in.operands[2], "the storage width");
                if (in.op == Op::StoreElement) operand_bits(in.operands[3], "the value");
                if (in.imm != 1 && in.imm != 2 && in.imm != 4 && in.imm != 8) fail("V2", at(id) + " has a declared width of " + std::to_string(in.imm));
                break;
            case Op::AllocObject:
            case Op::Append:
            case Op::FastOp:
                if (in.operands[0] == none || f_.insts[in.operands[0]].type != ValueType{Type::Int, 64}) {
                    fail("V2", at(id) + " takes a counter that is not a 64-bit integer");
                }
                if (in.op == Op::Append) {
                    pointer(in.operands[1], "its list");
                    if (in.operands[2] != none) operand_bits(in.operands[2], "the value");
                }
                for (std::uint32_t j = 0; j < in.count; ++j) operand_bits(f_.extras[in.extra + j], "an argument");
                if (in.aux >= f_.exits.size()) {
                    fail("V2", at(id) + " names an exit that does not exist");
                } else if (f_.exits[in.aux]->kind != nvr::ExitKind::State) {
                    fail("V2", at(id) + " names an exit that is no state operation");
                } else if (in.op == Op::Append) {
                    append(id, in);
                } else if (in.op == Op::FastOp && removes_last(in.imm)) {
                    pointer(in.operands[1], "its list");
                    removal(id, in);
                } else if (in.op == Op::AllocObject && in.count != 0) {
                    object_fields(id, in);
                }
                break;
            case Op::TextEqual:
                pointer(in.operands[0], "its left text");
                pointer(in.operands[1], "its right text");
                break;
            case Op::TextKernel:
                if (in.operands[0] == none || f_.insts[in.operands[0]].type != ValueType{Type::Int, 64}) {
                    fail("V2", at(id) + " takes a counter that is not a 64-bit integer");
                }
                pointer(in.operands[1], "its text entry");
                if (in.operands[2] == none || f_.insts[in.operands[2]].type != ValueType{Type::Int, 64}) {
                    fail("V2", at(id) + " takes a kernel counter that is not a 64-bit integer");
                }
                break;
            case Op::PureKernel: {
                if (in.operands[0] == none || f_.insts[in.operands[0]].type != ValueType{Type::Int, 64}) {
                    fail("V2", at(id) + " takes a counter that is not a 64-bit integer");
                }
                if (in.operands[2] == none || f_.insts[in.operands[2]].type != ValueType{Type::Int, 64}) {
                    fail("V2", at(id) + " takes a kernel counter that is not a 64-bit integer");
                }
                if (!pure_kernel_shape(in)) break;  // V17
                const auto& info = kernels::kKernels[in.imm];
                auto next = in.extra;
                for (std::size_t p = 0; p < detail::pure_kernel_arguments(info); ++p) {
                    if (info.params[p] == kernels::Kind::Text) {
                        pointer(f_.extras[next++], "a text entry");
                        ++next;  // the length: V17
                        continue;
                    }
                    const auto v = f_.extras[next++];
                    const auto type = v == none ? ValueType{} : f_.insts[v].type;
                    const auto width = kernels::scalar_width(info.params[p]);
                    // A float may be a constant of its bits, as one of any operation may.
                    const bool constant = v != none && f_.insts[v].op == Op::Const && type.type == Type::Int;
                    if (kernels::float_kind(info.params[p]) ? type != ValueType{Type::F64, 64} && !constant
                                                            : type.type != Type::Int || type.width > width) {
                        fail("V2", at(id) + " passes a " + type_name(type) + " as a " +
                                       std::string(kernels::neura_scalar_name(info.params[p])));
                    }
                }
                const auto result = detail::pure_kernel_result(info);
                const auto expected = result == kernels::Kind::F64    ? ValueType{Type::F64, 64}
                                      : result == kernels::Kind::Bool ? ValueType{Type::Int, 1}
                                                                      : ValueType{Type::Int, static_cast<std::uint8_t>(kernels::scalar_width(result))};
                if (in.type != expected) fail("V2", at(id) + " has the type " + type_name(in.type) + ", not its kernel's");
                break;
            }
            case Op::TextRun: {
                if (!inline_insertions(f_.variant)) fail("V2", at(id) + " bypasses the variant's required state helper");
                // A narrower value, as a folded constant is, stands for itself
                // zero-extended, as in a Phi.
                const auto word = [&](std::uint32_t v) {
                    return v != none && f_.insts[v].type.type == Type::Int && f_.insts[v].type.width <= 32;
                };
                const auto index = in.operands[2];
                const auto end = in.operands[3];
                if (in.operands[0] == none || f_.insts[in.operands[0]].type != ValueType{Type::Int, 64}) {
                    fail("V2", at(id) + " takes a counter that is not a 64-bit integer");
                }
                if (in.type != ValueType{Type::Int, 32} || !word(index) || !word(end)) {
                    fail("V2", at(id) + " runs over indices that are not integers of at most 32 bits");
                }
                if (in.count != 2) fail("V2", at(id) + " does not take a list and a text");
                for (std::uint32_t j = 0; j < in.count; ++j) {
                    const auto entry = f_.extras[in.extra + j];
                    if (j == 1 && entry != none && f_.insts[entry].op == Op::RunConst) {
                        literal_run(id, in);
                    } else {
                        pointer(entry, "an entry");
                    }
                }
                const auto charge = run_charge(in.imm);
                const auto steps = task_variant(f_.variant) ? packed::steps(charge) : charge;
                const auto group = run_group(in.imm);
                if (group == 0 || group > 8 || steps < 3 || charge > 0x7FFFFFFFU) {
                    fail("V2", at(id) + " has a turn that is no loop's");
                } else if (const auto batch = run_batch(in.imm); batch % group != 0 || batch == group) {
                    fail("V2", at(id) + " has an append-run that is no loop's");
                }
                break;
            }
            case Op::RunCounter:
            case Op::RunByte: {
                const auto run = in.operands[in.op == Op::RunCounter ? 1 : 0];
                const auto index = in.operands[in.op == Op::RunCounter ? 2 : 1];
                if (run == none || f_.insts[run].op != Op::TextRun || index != f_.insts[run].operands[2]) {
                    fail("V2", at(id) + " is not of a run and its index");
                    break;
                }
                const auto& made = f_.insts[run];
                if (in.op == Op::RunCounter) {
                    if (in.type != ValueType{Type::Int, 64} || in.operands[0] != made.operands[0] || in.imm != made.imm) {
                        fail("V2", at(id) + " does not count its run's turns");
                    }
                    break;
                }
                if (in.type != ValueType{Type::Int, 8} || made.count != 2 || in.operands[2] != f_.extras[made.extra + 1] ||
                    byte_group(in.imm) != run_group(made.imm) || byte_place(in.imm) >= byte_group(in.imm) ||
                    byte_batch(in.imm) != run_batch(made.imm) || f_.insts[in.operands[2]].op == Op::RunConst) {
                    fail("V2", at(id) + " does not read its run's text");
                }
                operand_bits(in.operands[3], "the byte before");
                break;
            }
            case Op::Select:
                integer_operand(in.operands[0], "its index");
                for (std::uint32_t j = 0; j < in.count; ++j) operand_bits(f_.extras[in.extra + j], "a choice");
                break;
            case Op::StateCall:
            case Op::Helper:
            case Op::Call:
                if (in.op == Op::Helper && in.aux < f_.exits.size()) {
                    const auto& exit = *f_.exits[in.aux];
                    if (exit.kind != nvr::ExitKind::State && exit.kind != nvr::ExitKind::Host && !tier2::scheduler_read(exit) &&
                        !tier2::channel_transfer(exit)) {
                        fail("V2", at(id) + " names an exit that no helper runs");
                    }
                }
                if (in.op == Op::StateCall && (in.flags & CheckReference) == 0 && in.aux < f_.exits.size()) {
                    const auto& exit = *f_.exits[in.aux];
                    if (exit.kind != nvr::ExitKind::State && !tier2::task_operation_in_place(exit)) {
                        fail("V2", at(id) + " names an exit that no program makes in place");
                    }
                }
                if ((in.flags & CheckReference) != 0) {
                    operand_bits(in.operands[0], "the reference");
                } else {
                    for (std::uint32_t j = 0; j < in.count; ++j) operand_bits(f_.extras[in.extra + j], "an argument");
                }
                break;
            default: break;
            }
        }
    }

    // --- What may have been written into the frame, by op -------------------------

    // A TextRun over a text constant itself: the image's bytes, all of them,
    // one a turn.
    void literal_run(std::uint32_t id, const Inst& in) {
        const auto constant = f_.insts[f_.extras[in.extra + 1]].imm;
        if (constant >= image_.constants.size()) {
            fail("V2", at(id) + " appends a constant the image does not have");
            return;
        }
        const auto& made = image_.constants[constant];
        const auto kind = image_.types[made.type].kind;
        const auto known = f_.literals.find(static_cast<std::uint32_t>(constant));
        if ((kind != nvr::TypeKind::Text && kind != nvr::TypeKind::Bytes) || known == f_.literals.end() ||
            !std::equal(known->second.begin(), known->second.end(), made.payload.begin(), made.payload.end(),
                        [](char a, std::uint8_t b) { return static_cast<std::uint8_t>(a) == b; })) {
            fail("V2", at(id) + " does not append the image's constant");
            return;
        }
        const auto size = made.payload.size();
        const auto end = in.operands[3];
        if (size == 0 || size > literal_bytes || run_group(in.imm) != 1 || end == none || f_.insts[end].op != Op::Const ||
            f_.insts[end].imm != size) {
            fail("V2", at(id) + " does not append a short constant whole, one byte a turn");
        }
        if (task_variant(f_.variant) && size * packed::steps(run_charge(in.imm)) > packed::kernel_steps) {
            fail("V2", at(id) + " has more steps than a run with tasks counts");
        }
    }

    // The physical frame's level of a frame state: the last of its chain.
    std::uint32_t physical_level(std::uint32_t s) const {
        for (std::uint32_t depth = 0; f_.states[s].caller != none && f_.states[s].caller < f_.states.size() && depth < 64; ++depth) {
            s = f_.states[s].caller;
        }
        return s;
    }

    // The slots (first half) and flags (second half) a write-back stores, and
    // a call's result slot, which the callee's return writes.
    void writes_of(const Inst& in, std::span<std::uint64_t> written) {
        const std::size_t count = f_.slot_count;
        if ((in.op == Op::WriteBack || fast_path(in.op)) && in.state < f_.states.size()) {
            // A write-back and the slow path of a fast path write the
            // physical frame, the last level of the chain.
            add_bits(written, frame_words(physical_level(in.state)).written);
        } else if (in.op == Op::Call && in.aux < f_.exits.size()) {
            const auto slot = f_.exits[in.aux]->result_slot;
            // The words after the first of a multi-word callee (NVR 1.7).
            const auto words = in.imm < image_.functions.size() ? image_.functions[in.imm].more_results.size() : 0;
            for (std::size_t word = 0; slot != none && word <= words && slot + word < count; ++word) {
                set_bit(written, slot + word);
                set_bit(written, count + slot + word);
            }
        }
    }

    // What one level of a frame state says of the physical frame, slots in
    // the first half and flags in the second: what recovery writes, and what
    // it leaves because the frame is said to hold it. Built once per state.
    struct FrameWords {
        std::span<std::uint64_t> written;
        std::span<std::uint64_t> unchanged;
    };

    FrameWords frame_words(std::uint32_t s) {
        const std::size_t count = f_.slot_count;
        if (frame_row_.empty()) frame_row_.assign(f_.states.size(), none);
        if (frame_row_[s] == none) {
            frame_row_[s] = static_cast<std::uint32_t>(frame_words_.size() / std::max<std::size_t>(1, 2 * frame_width_));
            frame_words_.resize(frame_words_.size() + 2 * frame_width_, 0);
            const std::span<std::uint64_t> row(frame_words_.data() + frame_words_.size() - 2 * frame_width_, 2 * frame_width_);
            const auto written = row.first(frame_width_);
            const auto unchanged = row.last(frame_width_);
            const auto& state = f_.states[s];
            for (std::size_t r = 0; r < count && r < state.slots.size(); ++r) {
                const auto kind = state.slots[r].kind;
                if (kind == StateSlot::Kind::Value || kind == StateSlot::Kind::Const) set_bit(written, r);
                if (kind == StateSlot::Kind::Unchanged) set_bit(unchanged, r);
                if (r >= state.flags.size()) continue;
                const bool kept = state.flags[r].kind == StateFlag::Kind::Unchanged;
                // V3 proves a Dead slot is written before it is read: that
                // write sets its flag, and nothing reads the old one.
                if (kept && kind == StateSlot::Kind::Dead) continue;
                set_bit(kept ? unchanged : written, count + r);
            }
        }
        const std::span<std::uint64_t> row(frame_words_.data() + std::size_t{frame_row_[s]} * 2 * frame_width_, 2 * frame_width_);
        return {row.first(frame_width_), row.last(frame_width_)};
    }

    // For each op with a frame state, the slots and flags that may have been
    // written into the frame before it runs: a forward union over the graph
    // from the entries, in `written_before`.
    void frame_writes() {
        const auto n = f_.blocks.size();
        frame_width_ = words_for(2 * static_cast<std::size_t>(f_.slot_count));
        const auto width = frame_width_;
        std::vector<std::uint64_t> starts(n * width, 0);
        std::vector<std::uint64_t> made(n * width, 0);
        const auto row = [&](std::vector<std::uint64_t>& rows, std::size_t b) { return std::span(rows.data() + b * width, width); };
        for (std::uint32_t b = 0; b < n; ++b) {
            if (!reachable(b)) continue;
            for (const auto id : f_.blocks[b].insts) writes_of(f_.insts[id], row(made, b));
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto b : order_) {
                if (b == root_) continue;
                for (const auto next : f_.blocks[b].succs) {
                    for (std::size_t i = 0; i < width; ++i) {
                        const auto more = (starts[b * width + i] | made[b * width + i]) & ~starts[next * width + i];
                        starts[next * width + i] |= more;
                        changed = changed || more != 0;
                    }
                }
            }
        }
        // The ops between two writes share one row.
        written_row_.assign(f_.insts.size(), none);
        std::vector<std::uint64_t> current(width);
        for (std::uint32_t b = 0; b < n; ++b) {
            if (!reachable(b)) continue;
            std::copy_n(starts.begin() + static_cast<std::ptrdiff_t>(b * width), width, current.begin());
            bool kept = false;
            for (const auto id : f_.blocks[b].insts) {
                const auto& in = f_.insts[id];
                if (in.state != none) {
                    if (!kept) written_before_.insert(written_before_.end(), current.begin(), current.end());
                    kept = true;
                    written_row_[id] = static_cast<std::uint32_t>(written_before_.size() / std::max<std::size_t>(1, width)) - 1;
                }
                if (in.op == Op::WriteBack || in.op == Op::Call || fast_path(in.op)) {
                    writes_of(in, current);
                    kept = false;
                }
            }
        }
    }

    // The slots and flags written before `id`, an op with a frame state in a
    // block that an entry reaches.
    std::span<const std::uint64_t> written_before(std::uint32_t id) const {
        return {written_before_.data() + std::size_t{written_row_[id]} * frame_width_, frame_width_};
    }

    // --- Frame states -----------------------------------------------------------

    void states() {
        // Many ops share one state. What the rules say of a chain itself does
        // not depend on the op, but for the values it names, which must be
        // available there, and the scalars it omits, which only some ops may.
        // Once an op has passed, the definitions of the values all dominate
        // it, so one of them, the last, is dominated by all the others: they
        // are available wherever that one is.
        struct Accepted {
            bool chain = false;   // some op has passed
            bool omits = false;   // the chain has a Dead slot
            std::uint32_t last = none;  // the last definition the chain names
        };
        std::vector<Accepted> accepted(f_.states.size());
        // A listed state's writes are exactly the slots it writes, in order:
        // recovery visits no other slot (tier3_write_level).
        for (std::uint32_t s = 0; s < f_.states.size(); ++s) {
            const auto& state = f_.states[s];
            if (!state.writes_listed || state.flags.size() != state.slots.size()) continue;
            std::size_t listed = 0;
            bool same = true;
            for (std::uint32_t slot = 0; same && slot < state.slots.size(); ++slot) {
                if (!state_writes(state, slot)) continue;
                same = listed < state.writes.size() && state.writes[listed] == slot;
                ++listed;
            }
            if (!same || listed != state.writes.size()) {
                fail("V3", "frame state " + std::to_string(s) + " lists other writes than its slots and flags make");
            }
        }
        // A leave ends the activation outside native code: the frame it
        // leaves is written first, by a write-back of the commit state of
        // the physical frame at the block the leave goes to.
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            if (!reachable(b)) continue;
            const auto& insts = f_.blocks[b].insts;
            for (std::size_t k = 0; k < insts.size(); ++k) {
                const auto& leave = f_.insts[insts[k]];
                if (leave.op != Op::Leave) continue;
                const bool preceded = k > 0 && f_.insts[insts[k - 1]].op == Op::WriteBack &&
                                      f_.insts[insts[k - 1]].state < f_.states.size();
                if (!preceded) {
                    fail("V3", at(insts[k]) + " is not directly preceded by a write-back");
                    continue;
                }
                const auto& state = f_.states[f_.insts[insts[k - 1]].state];
                if (state.caller != none || state.function != f_.function || state.block != leave.imm) {
                    fail("V3", at(insts[k]) + " is preceded by a write-back of another frame or block");
                }
            }
        }
        // A host request served in place can wait, and its answer can collect:
        // what the run needs then is what the frame holds. V7 checks that the
        // request's state names every live reference; this, that the state is
        // in the frame: nothing between its write-back and the request writes
        // the frame or the heap, and both are in one block.
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            if (!reachable(b)) continue;
            std::uint32_t written = none;  // the state in the frame since the block's last effect
            for (const auto id : f_.blocks[b].insts) {
                const auto& in = f_.insts[id];
                if (host_request(in) && (written == none || written != in.state)) {
                    fail("V3", at(id) + " is a host request without the write-back of its state before it");
                }
                if (effect(in)) written = in.op == Op::WriteBack ? in.state : none;
            }
        }
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (block_of_[id] == none || !reachable(block_of_[id])) continue;
            if (!needs_state(in)) continue;
            if (in.state == none || in.state >= f_.states.size()) {
                fail("V3", at(id) + " has no frame state");
                continue;
            }
            auto& known = accepted[in.state];
            if (!known.chain || (known.omits && !detail::precommit_deopt(in)) ||
                (known.last != none && !available(known.last, block_of_[id], position_[id]))) {
                const auto before = violations_.size();
                state_chain(id);
                if (violations_.size() == before && !known.chain) {
                    known.chain = true;
                    const auto named = [&](std::uint32_t v) {
                        if (v == none) return;
                        if (known.last == none || !available(v, block_of_[known.last], position_[known.last])) known.last = v;
                    };
                    named(f_.states[in.state].blocks);
                    named(f_.states[in.state].kernel_steps);
                    for (auto s = in.state; s != none; s = f_.states[s].caller) {
                        for (const auto& slot : f_.states[s].slots) {
                            known.omits = known.omits || slot.kind == StateSlot::Kind::Dead;
                            if (slot.kind == StateSlot::Kind::Value) named(static_cast<std::uint32_t>(slot.value));
                        }
                        for (const auto& flag : f_.states[s].flags) {
                            if (flag.kind == StateFlag::Kind::Value) named(flag.value);
                        }
                    }
                }
            }
            // An entry the frame is said to hold already must not have been
            // written since the activation started.
            const auto level = physical_level(in.state);
            const auto& root = f_.states[level];
            if (root.function != f_.function) continue;
            const auto before = written_before(id);
            const auto unchanged = frame_words(level).unchanged;
            bool wrong = false;
            for (std::size_t w = 0; w < before.size(); ++w) wrong = wrong || (before[w] & unchanged[w]) != 0;
            if (!wrong) continue;
            const std::size_t count = f_.slot_count;
            for (std::size_t r = 0; r < count && r < root.slots.size(); ++r) {
                if (test_bit(unchanged, r) && test_bit(before, r)) {
                    fail("V3", at(id) + " has a frame state that leaves slot " + std::to_string(r) +
                                   " unchanged after the frame's slot was written");
                }
                if (test_bit(unchanged, count + r) && test_bit(before, count + r)) {
                    fail("V3", at(id) + " has a frame state that leaves the flag of slot " + std::to_string(r) +
                                   " unchanged after it was written");
                }
            }
        }
    }

    // Whether the op `id` writes the frame and goes on after an exit that
    // nothing observes, or is the write-back before such an op, which has
    // the same state and answers for it.
    bool resumes_unobserved(std::uint32_t id) {
        const auto& in = f_.insts[id];
        if (in.op == Op::WriteBack) {
            const auto& insts = f_.blocks[block_of_[id]].insts;
            for (auto k = static_cast<std::size_t>(position_[id]) + 1; k < insts.size(); ++k) {
                const auto& next = f_.insts[insts[k]];
                if (goes_on_after_exit(next)) return next.state == in.state && resumes_unobserved(insts[k]);
                if (effect(next) || needs_state(next)) return false;
            }
            return false;
        }
        if (!goes_on_after_exit(in) || in.aux >= f_.exits.size()) return false;
        return !frame_reads_.observed(*f_.exits[in.aux]);
    }

    // The rules of a frame state's chain at the op `id`, but for what the
    // frame is said to hold already.
    void state_chain(std::uint32_t id) {
        const auto& in = f_.insts[id];
        // The chain, innermost first.
        std::uint32_t depth = 0;
        std::uint32_t s = in.state;
        const FrameState* callee = nullptr;
        bool good = true;
        while (s != none) {
            if (s >= f_.states.size() || ++depth > 64) {
                fail("V3", at(id) + " has a frame state chain that does not end");
                good = false;
                break;
            }
            const auto& state = f_.states[s];
            if (state.function >= image_.functions.size()) {
                fail("V3", at(id) + " has a frame state of a function that does not exist");
                good = false;
                break;
            }
            const auto slots = image_.functions[state.function].frame_types.size();
            if (state.slots.size() != slots || state.flags.size() != slots) {
                fail("V3", at(id) + " has a frame state with " + std::to_string(state.slots.size()) +
                               " slots and " + std::to_string(state.flags.size()) + " flags for a frame of " +
                               std::to_string(slots));
                good = false;
            }
            if (state.program >= f_.programs.size()) {
                fail("V3", at(id) + " has a frame state of a program that does not exist");
                good = false;
            }
            for (std::uint32_t r = 0; r < state.slots.size(); ++r) {
                const auto& slot = state.slots[r];
                if (slot.kind == StateSlot::Kind::Dead) {
                    if (!sparse_frames(f_.variant) || !(detail::precommit_deopt(in) || resumes_unobserved(id)) ||
                        frame_reads_.needs(state.function, state.block, r)) {
                        fail("V3", at(id) + " omits a scalar needed at its frame continuation");
                        good = false;
                    }
                    // An op that resumes after its exit goes on there.
                    if (callee == nullptr && goes_on_after_exit(in) && r != f_.exits[in.aux]->result_slot &&
                        frame_reads_.needs(state.function, f_.exits[in.aux]->resume, r)) {
                        fail("V3", at(id) + " omits a scalar needed after its exit");
                        good = false;
                    }
                    // A caller goes on where its callee returns, after the
                    // assignments of the call's own step, which its block's
                    // liveness counts as made (prune_dead_frame_slots).
                    if (callee != nullptr) {
                        const auto words = 1 + image_.functions[callee->function].more_results.size();
                        const bool result = callee->return_slot != none && r >= callee->return_slot &&
                                            r - callee->return_slot < words;
                        if (frame_reads_.callee_observes(callee->function)) {
                            fail("V3", at(id) + " omits a caller's scalar that its callee can show");
                            good = false;
                        }
                        if (!result && frame_reads_.needs(state.function, callee->return_block, r)) {
                            fail("V3", at(id) + " omits a caller's scalar that is needed where its callee returns");
                            good = false;
                        }
                    }
                }
                if (slot.kind != StateSlot::Kind::Value) continue;
                const auto v = static_cast<std::uint32_t>(slot.value);
                if (v >= f_.insts.size() || block_of_[v] == none ||
                    !available(v, block_of_[id], position_[id])) {
                    fail("V3", at(id) + " names a slot value that does not dominate it");
                    good = false;
                }
            }
            for (const auto& flag : state.flags) {
                if (flag.kind != StateFlag::Kind::Value) continue;
                if (flag.value >= f_.insts.size() || block_of_[flag.value] == none ||
                    !available(flag.value, block_of_[id], position_[id])) {
                    fail("V3", at(id) + " names a flag value that does not dominate it");
                    good = false;
                }
            }
            if (state.caller == none && state.function != f_.function) {
                fail("V3", at(id) + " has a frame state chain that ends in another function's frame");
                good = false;
            }
            if (state.program < f_.programs.size() && f_.programs[state.program] != nullptr &&
                f_.programs[state.program]->function != state.function) {
                fail("V3", at(id) + " has a frame state whose program is another function's");
                good = false;
            }
            if (state.caller != none && !called_at(state)) {
                fail("V3", at(id) + " has an inlined frame whose caller's block is not a call of it with its "
                                    "return slot and block");
                good = false;
            }
            callee = &state;
            s = state.caller;
        }
        if (good && depth > f_.max_inline_depth + 1) {
            fail("V3", at(id) + " has " + std::to_string(depth - 1) + " inlined frames, more than the " +
                           std::to_string(f_.max_inline_depth) + " the program declares");
        }
        const auto& leaf = f_.states[in.state];
        const auto counter = [&](std::uint32_t v, const char* what) {
            if (v == none) return false;
            if (v >= f_.insts.size() || block_of_[v] == none || !available(v, block_of_[id], position_[id]) ||
                f_.insts[v].type.type != Type::Int || f_.insts[v].type.width != 64) {
                fail("V3", at(id) + " has a frame state whose " + what + " is not a counter that dominates it");
            }
            return true;
        };
        if (!counter(leaf.blocks, "block count")) fail("V3", at(id) + " has a frame state without a block count");
        counter(leaf.kernel_steps, "kernel step count");
    }

    // Slots that share an entry flag (Region::Entry::flags) are one value in
    // the generated code. A deoptimization can leave the flag of a dead slot
    // behind the reference's, so such a slot shares none with a live one.
    void entry_flags() {
        if (f_.region == nullptr || !f_.region->program || f_.region->function >= image_.functions.size()) return;
        const auto function = f_.region->function;
        for (const auto& entry : f_.region->entries) {
            std::map<std::uint32_t, bool> classes;
            for (std::uint32_t slot = 0; slot < entry.flags.size(); ++slot) {
                const auto fact = entry.flags[slot];
                if (fact <= 1 || fact == tier2::Region::flag_unknown) continue;
                auto it = frame_liveness_.find(function);
                if (it == frame_liveness_.end()) {
                    it = frame_liveness_.emplace(function, detail::FrameLiveness(image_, function)).first;
                }
                const bool dead = it->second.dead_scalar(entry.block, slot);
                if (classes.try_emplace(fact, dead).first->second != dead) {
                    fail("V3", "the entry at block " + std::to_string(entry.block) + " gives slot " + std::to_string(slot) +
                                   " one initialized flag with a slot that is " + (dead ? "live" : "dead") + " there");
                }
            }
        }
    }

    // An inlined frame's caller level stands at its call block: a block of
    // the caller's function with a call exit to the frame's function whose
    // result slot and resume block are the frame's return slot and block.
    bool called_at(const FrameState& state) const {
        if (state.caller >= f_.states.size()) return false;
        const auto& caller = f_.states[state.caller];
        if (caller.function >= image_.functions.size()) return false;
        const auto& blocks = image_.functions[caller.function].blocks;
        if (caller.block >= blocks.size()) return false;
        for (const auto& exit : blocks[caller.block].exits) {
            if (exit.kind == nvr::ExitKind::Call && exit.target == state.function &&
                exit.result_slot == state.return_slot && exit.resume == state.return_block) {
                return true;
            }
        }
        return false;
    }

    // --- V4: effects keep their program order -----------------------------------

    void order() {
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            const auto& block = f_.blocks[b];
            if (!reachable(b)) continue;
            std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> last;
            for (const auto id : block.insts) {
                const auto& in = f_.insts[id];
                if (!effect(in)) continue;
                if (in.origin_block != block.origin_block || in.origin_function != block.origin_function) {
                    fail("V4", at(id) + " is in a block of another image block's code");
                }
                const auto key = std::make_pair(in.origin_function, in.origin_block);
                const auto found = last.find(key);
                if (found != last.end() && found->second >= in.origin_seq) {
                    fail("V4", at(id) + " runs before an effect that came before it in the program");
                }
                last[key] = in.origin_seq;
            }
        }
    }

    // --- V5: no check after an effect of its image block ------------------------

    void commit_rule() {
        const auto n = f_.blocks.size();
        // committed_in[b]: some path from the start of the image block's
        // execution to the start of b has run a committing op of the block.
        std::vector<std::uint8_t> in_state(n, 0);
        std::vector<std::uint8_t> out_state(n, 0);
        for (bool changed = true; changed;) {
            changed = false;
            for (std::uint32_t b = 0; b < n; ++b) {
                if (!reachable(b)) continue;
                const auto& block = f_.blocks[b];
                std::uint8_t in = 0;
                if (!block.image_start) {
                    for (const auto p : block.preds) {
                        if (f_.blocks[p].origin_block == block.origin_block &&
                            f_.blocks[p].origin_function == block.origin_function) {
                            in |= out_state[p];
                        }
                    }
                }
                std::uint8_t out = in;
                for (const auto id : block.insts) {
                    if (commits(f_.insts[id])) out = 1;
                }
                if (in != in_state[b] || out != out_state[b]) {
                    in_state[b] = in;
                    out_state[b] = out;
                    changed = true;
                }
            }
        }
        for (std::uint32_t b = 0; b < n; ++b) {
            if (!reachable(b)) continue;
            bool committed = in_state[b] != 0;
            for (const auto id : f_.blocks[b].insts) {
                const auto& in = f_.insts[id];
                // The check of a state operation is its own commit: a block
                // has one such op, which a check cannot follow.
                if ((in.flags & Checked) != 0 && committed && in.op != Op::Return) {
                    fail("V5", at(id) + " is a check that runs after an effect of its block");
                }
                if (commits(in)) committed = true;
            }
        }
    }

    // --- V6: pointers ---------------------------------------------------------------

    // Values live after each instruction, by backward dataflow over the values
    // `wanted` selects, as rows of bits.
    struct Liveness {
        std::size_t width = 0;
        // live-out of each block, a row of `width` words.
        std::vector<std::uint64_t> out;
        std::vector<std::uint32_t> index;
        std::vector<std::uint32_t> values;
    };

    // Takes the instruction `id`, met going backwards, into `current`: ends
    // the life of the value it defines and starts that of each value it and
    // its frame state read. `applied` is the last state whose values are in
    // `current` already, for the ops in a row that share one.
    void live_before(const Liveness& live, std::uint32_t id, std::span<std::uint64_t> current, std::uint32_t& applied) const {
        const auto& inst = f_.insts[id];
        if (const auto own = live.index[id]; own != none) {
            clear_bit(current, own);
            applied = none;
        }
        if (inst.op == Op::Phi) return;
        const auto read = [&](std::uint32_t v) {
            if (live.index[v] != none) set_bit(current, live.index[v]);
        };
        each_use(inst, read);
        if (inst.state != none && inst.state != applied) {
            for (const auto v : state_values(inst.state)) {
                if (v < live.index.size()) read(v);
            }
            applied = inst.state;
        }
    }

    template <typename Wanted>
    Liveness liveness(Wanted&& wanted) {
        Liveness result;
        result.index.assign(f_.insts.size(), none);
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            if (block_of_[id] != none && wanted(f_.insts[id])) {
                result.index[id] = static_cast<std::uint32_t>(result.values.size());
                result.values.push_back(id);
            }
        }
        const auto n = f_.blocks.size();
        const auto width = words_for(result.values.size());
        result.width = width;
        result.out.assign(n * width, 0);
        if (width == 0) return result;
        // What one block does to the set is the same in every round: the
        // values its edges carry to phis, the ones it defines, and the ones
        // it reads before it defines them.
        std::vector<std::uint64_t> carried(n * width, 0);
        std::vector<std::uint64_t> defined(n * width, 0);
        std::vector<std::uint64_t> read(n * width, 0);
        const auto row = [&](std::vector<std::uint64_t>& rows, std::size_t b) { return std::span(rows.data() + b * width, width); };
        for (const auto b : order_) {
            if (b == root_) continue;
            for (const auto s : f_.blocks[b].succs) {
                // A phi of the successor reads the value this edge carries.
                const auto& successor = f_.blocks[s];
                for (std::size_t k = 0; k < successor.preds.size(); ++k) {
                    if (successor.preds[k] != b) continue;
                    for (const auto id : successor.insts) {
                        const auto& phi = f_.insts[id];
                        if (phi.op != Op::Phi) break;
                        const auto v = f_.extras[phi.extra + k];
                        if (result.index[v] != none) set_bit(row(carried, b), result.index[v]);
                    }
                }
            }
            const auto& insts = f_.blocks[b].insts;
            auto applied = none;
            for (std::size_t k = insts.size(); k-- > 0;) {
                if (const auto own = result.index[insts[k]]; own != none) set_bit(row(defined, b), own);
                live_before(result, insts[k], row(read, b), applied);
            }
        }
        // `carried` grows into the live-out rows, `read` into the live-in
        // ones: a union over the successors from the blocks' own sets.
        result.out = std::move(carried);
        for (bool changed = true; changed;) {
            changed = false;
            for (auto i = order_.size(); i-- > 0;) {
                const auto b = order_[i];
                if (b == root_) continue;
                const auto out = row(result.out, b);
                for (const auto s : f_.blocks[b].succs) add_bits(out, row(read, s));
                const auto in = row(read, b);
                const auto ends = row(defined, b);
                for (std::size_t w = 0; w < width; ++w) {
                    const auto more = out[w] & ~ends[w] & ~in[w];
                    in[w] |= more;
                    changed = changed || more != 0;
                }
            }
        }
        return result;
    }

    // For each instruction of block `b` that `asked` selects, in the order of
    // the block: its position, and the wanted values live just after it
    // (excluding the one it defines), in increasing order.
    template <typename Asked>
    std::vector<std::pair<std::size_t, std::vector<std::uint32_t>>> live_after(const Liveness& live, std::uint32_t b,
                                                                               Asked&& asked) const {
        std::vector<std::pair<std::size_t, std::vector<std::uint32_t>>> points;
        const auto& insts = f_.blocks[b].insts;
        const auto first = std::find_if(insts.begin(), insts.end(), [&](std::uint32_t id) { return asked(f_.insts[id]); });
        if (first == insts.end()) return points;
        const auto begin = live.out.begin() + static_cast<std::ptrdiff_t>(b * live.width);
        std::vector<std::uint64_t> current(begin, begin + static_cast<std::ptrdiff_t>(live.width));
        auto applied = none;
        for (std::size_t k = insts.size(); k-- > static_cast<std::size_t>(first - insts.begin());) {
            if (asked(f_.insts[insts[k]])) {
                std::vector<std::uint32_t> list;
                for (std::size_t w = 0; w < current.size(); ++w) {
                    for (auto word = current[w]; word != 0; word &= word - 1) {
                        const auto v = live.values[w * 64 + static_cast<std::size_t>(std::countr_zero(word))];
                        if (v != insts[k]) list.push_back(v);
                    }
                }
                points.emplace_back(k, std::move(list));
            }
            live_before(live, insts[k], current, applied);
        }
        std::reverse(points.begin(), points.end());
        return points;
    }

    // The values a frame state and its callers' states name. The function does
    // not change while it is checked, and the liveness rules ask for the same
    // states once per safepoint, so each state's list is built once.
    const std::vector<std::uint32_t>& state_values(std::uint32_t s) const {
        static const std::vector<std::uint32_t> nothing;
        if (s >= f_.states.size()) return nothing;
        if (state_values_.empty()) state_values_.resize(f_.states.size());
        auto& cached = state_values_[s];
        if (!cached) cached = collect_state_values(s);
        return *cached;
    }

    std::vector<std::uint32_t> collect_state_values(std::uint32_t s) const {
        std::vector<std::uint32_t> list;
        for (std::uint32_t depth = 0; s != none && s < f_.states.size() && depth < 64; ++depth) {
            const auto& state = f_.states[s];
            if (state.blocks != none) list.push_back(state.blocks);
            if (state.kernel_steps != none) list.push_back(state.kernel_steps);
            for (const auto& slot : state.slots) {
                if (slot.kind == StateSlot::Kind::Value) list.push_back(static_cast<std::uint32_t>(slot.value));
            }
            for (const auto& flag : state.flags) {
                if (flag.kind == StateFlag::Kind::Value) list.push_back(flag.value);
            }
            s = state.caller;
        }
        return list;
    }

    void pointers() {
        const auto is_ptr = [](const Inst& in) { return in.type.type == Type::Ptr; };
        bool any = false;
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            if (block_of_[id] != none && is_ptr(f_.insts[id])) any = true;
        }
        // Whether a frame state names a pointer, found once per state.
        enum class Names : std::uint8_t { Unknown, Values, Pointer };
        std::vector<Names> names(f_.states.size(), Names::Unknown);
        const auto names_pointer = [&](std::uint32_t s) {
            if (s >= names.size()) return false;
            if (names[s] == Names::Unknown) {
                const auto& values = state_values(s);
                names[s] = std::any_of(values.begin(), values.end(),
                                       [&](std::uint32_t v) { return v < f_.insts.size() && is_ptr(f_.insts[v]); })
                               ? Names::Pointer
                               : Names::Values;
            }
            return names[s] == Names::Pointer;
        };
        // A pointer in a frame state or as an argument of a helper.
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (block_of_[id] == none || !reachable(block_of_[id])) continue;
            if (in.op == Op::Helper || in.op == Op::Call || fast_path(in.op) ||
                (in.op == Op::StateCall && (in.flags & CheckReference) == 0)) {
                for (std::uint32_t j = 0; j < in.count; ++j) {
                    const auto v = f_.extras[in.extra + j];
                    if (v < f_.insts.size() && is_ptr(f_.insts[v])) fail("V6", at(id) + " takes a pointer as an argument");
                }
            }
            if (names_pointer(in.state)) fail("V6", at(id) + " has a frame state that names a pointer");
        }
        if (!any) return;
        const auto live = liveness(is_ptr);
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            if (!reachable(b)) continue;
            const auto& insts = f_.blocks[b].insts;
            const auto points = live_after(live, b, [](const Inst& in) { return in.op == Op::Widen || in.op == Op::TextRun || safepoint(in); });
            for (const auto& [k, after] : points) {
                // A Widen moves the elements of an array or list, a TextRun
                // those of its list: no data pointer read before one is used
                // after it.
                if (f_.insts[insts[k]].op == Op::Widen || f_.insts[insts[k]].op == Op::TextRun) {
                    for (const auto v : after) {
                        if (f_.insts[v].op == Op::LoadData) {
                            fail("V6", "data pointer %" + std::to_string(v) + " is live across " + at(insts[k]));
                        }
                    }
                }
                if (!safepoint(f_.insts[insts[k]])) continue;
                // An inline allocation, append or fast op frees no entry a
                // frame names and moves none, so an entry pointer may live
                // across one: roots() checks that a frame holds its handle
                // there. A data pointer may not (an append moves the data),
                // and nothing may across a helper, a call or a state call.
                const bool keeps_entries = fast_path(f_.insts[insts[k]].op);
                for (const auto v : after) {
                    if (keeps_entries && f_.insts[v].op == Op::Lookup) continue;
                    fail("V6", "pointer %" + std::to_string(v) + " is live across " + at(insts[k]));
                }
            }
        }
        // A pointer phi on a loop's back edge, in a loop with a safepoint.
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            if (!reachable(b)) continue;
            for (const auto id : f_.blocks[b].insts) {
                const auto& phi = f_.insts[id];
                if (phi.op != Op::Phi) break;
                if (phi.type.type != Type::Ptr) continue;
                for (std::size_t k = 0; k < f_.blocks[b].preds.size(); ++k) {
                    const auto pred = f_.blocks[b].preds[k];
                    if (!dominates(b, pred)) continue;
                    // pred is on a back edge to b: any safepoint in the loop?
                    if (loop_has_safepoint(b, pred)) fail("V6", at(id) + " carries a pointer around a loop with a safepoint");
                }
            }
        }
    }

    // The blocks of the natural loop of the back edge pred -> head hold a safepoint.
    bool loop_has_safepoint(std::uint32_t head, std::uint32_t tail) const {
        std::vector<std::uint8_t> in_loop(f_.blocks.size(), 0);
        std::vector<std::uint32_t> work{tail};
        in_loop[head] = 1;
        in_loop[tail] = 1;
        while (!work.empty()) {
            const auto b = work.back();
            work.pop_back();
            if (b == head) continue;
            for (const auto p : f_.blocks[b].preds) {
                if (!in_loop[p]) {
                    in_loop[p] = 1;
                    work.push_back(p);
                }
            }
        }
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            if (!in_loop[b]) continue;
            for (const auto id : f_.blocks[b].insts) {
                if (safepoint(f_.insts[id])) return true;
            }
        }
        return false;
    }

    // --- V7: roots --------------------------------------------------------------------

    // For each value, the slot whose value at an entry it is (a load of the
    // slot at some entry, or a phi of only such loads of that slot): the
    // frame holds it while the slot is unchanged.
    std::vector<std::uint32_t> frame_slots() const {
        constexpr std::uint32_t unset = none - 1;
        std::vector<std::uint32_t> slot_of(f_.insts.size(), none);
        std::vector<std::uint32_t> phis;
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            if (block_of_[id] == none) continue;
            if (f_.insts[id].op == Op::EntryLoad) slot_of[id] = static_cast<std::uint32_t>(f_.insts[id].imm);
            else if (f_.insts[id].op == Op::Phi) {
                slot_of[id] = unset;
                phis.push_back(id);
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto phi : phis) {
                const auto& in = f_.insts[phi];
                auto meet = unset;
                for (std::uint32_t i = 0; i < in.count && meet != none; ++i) {
                    const auto operand = f_.extras[in.extra + i];
                    if (operand == phi) continue;
                    const auto s = slot_of[operand];
                    if (s == unset) continue;
                    if (s == none) meet = none;
                    else if (meet == unset) meet = s;
                    else if (meet != s) meet = none;
                }
                if (meet != slot_of[phi]) {
                    slot_of[phi] = meet;
                    changed = true;
                }
            }
        }
        for (auto& s : slot_of) {
            if (s == unset) s = none;
        }
        return slot_of;
    }

    void roots() {
        // The literal nil handle does not denote a heap entry. Folding a
        // reference phi to nil may turn a frame-state slot into a constant.
        // A phi whose inputs are all the nil literal, directly or through
        // other such phis, is nil too. Inlining leaves cycles of them for a
        // callee slot that no path assigns; they name no heap entry either.
        std::vector<std::uint8_t> nil(f_.insts.size(), 0);
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            nil[id] = in.type.type == Type::Ref && (in.op == Op::Phi || (in.op == Op::Const && in.imm == 0));
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
                const auto& in = f_.insts[id];
                if (!nil[id] || in.op != Op::Phi) continue;
                bool all = in.count != 0;
                for (std::uint32_t j = 0; all && j < in.count; ++j) {
                    const auto operand = f_.extras[in.extra + j];
                    all = operand < f_.insts.size() && nil[operand];
                }
                if (!all) {
                    nil[id] = 0;
                    changed = true;
                }
            }
        }
        const auto is_ref = [&](const Inst& in) {
            return in.type.type == Type::Ref && in.op != Op::RunConst &&
                   !nil[static_cast<std::size_t>(&in - f_.insts.data())];
        };
        bool any = false;
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            if (block_of_[id] != none && is_ref(f_.insts[id])) any = true;
        }
        // Without such a reference every lookup is of a constant, which the
        // collector always keeps.
        if (!any) return;
        const auto live = liveness(is_ref);
        // V6 checks live entries as well as live references. A pointer
        // can outlive the last direct use of its handle.
        const auto entries = liveness([](const Inst& in) { return in.op == Op::Lookup; });
        const auto frame_slot = frame_slots();
        std::vector<std::uint32_t> carried;  // detail::carried_values(), once a frame needs it
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            if (!reachable(b)) continue;
            const auto& insts = f_.blocks[b].insts;
            const auto points = live_after(live, b, [](const Inst& in) {
                return in.op == Op::Helper || in.op == Op::Call || fast_path(in.op);
            });
            if (points.empty()) continue;
            const auto pointers = live_after(entries, b, [](const Inst& in) { return fast_path(in.op); });
            auto pointer_point = pointers.begin();
            for (const auto& [k, after] : points) {
                const auto& in = f_.insts[insts[k]];
                // The entry pointers live after a fast path.
                static const std::vector<std::uint32_t> nothing;
                const auto& entries_after = fast_path(in.op) ? (pointer_point++)->second : nothing;
                if (in.state == none || in.state >= f_.states.size()) {
                    if (!entries_after.empty()) {
                        fail("V6", "a pointer is live across " + at(insts[k]) + ", which has no frame state");
                    }
                    continue;
                }
                // The values the state writes into the frames. The collector
                // reads a slot only where its flag is set. A phi or an entry
                // load can hold no more than its slot does where a flag that
                // is not known is clear; any other value is a reference all
                // the same, and such a slot does not keep it.
                std::vector<std::uint32_t> named;
                for (std::uint32_t s = in.state, depth = 0; s < f_.states.size() && depth < 64; s = f_.states[s].caller, ++depth) {
                    const auto& state = f_.states[s];
                    for (std::uint32_t r = 0; r < state.slots.size(); ++r) {
                        if (state.slots[r].kind != StateSlot::Kind::Value || state.slots[r].value >= f_.insts.size()) continue;
                        const auto v = static_cast<std::uint32_t>(state.slots[r].value);
                        const bool sometimes = r < state.flags.size() && state.flags[r].kind == StateFlag::Kind::Value;
                        if (sometimes && f_.insts[v].op != Op::Phi && f_.insts[v].op != Op::EntryLoad) continue;
                        named.push_back(v);
                    }
                }
                // The physical frame's level (the last of the chain: a slow
                // path inside inlined code materializes it as a write-back
                // writes it).
                auto root = in.state;
                for (std::uint32_t depth = 0; f_.states[root].caller != none && f_.states[root].caller < f_.states.size() && depth < 64;
                     ++depth) {
                    root = f_.states[root].caller;
                }
                const auto& physical = f_.states[root];
                std::vector<std::uint32_t> canonical_named;
                // Whether a frame holds the reference `v` at this safepoint.
                const auto held = [&](std::uint32_t v) {
                    if (std::find(named.begin(), named.end(), v) != named.end()) return true;
                    // An inlined frame can name another phi that carries the
                    // same value. The values of the frames are looked up on
                    // the first alias check and kept for this safepoint.
                    if (!named.empty()) {
                        if (carried.empty()) carried = detail::carried_values(f_);
                        if (canonical_named.empty()) {
                            canonical_named.reserve(named.size());
                            for (const auto id : named) canonical_named.push_back(carried[id]);
                            std::sort(canonical_named.begin(), canonical_named.end());
                        }
                        if (std::binary_search(canonical_named.begin(), canonical_named.end(), carried[v])) return true;
                    }
                    // The frame already holds an unchanged slot's value.
                    return frame_slot[v] != none && physical.caller == none && frame_slot[v] < physical.slots.size() &&
                           physical.slots[frame_slot[v]].kind == StateSlot::Kind::Unchanged &&
                           frame_slot[v] < 2 * std::size_t{f_.slot_count} && !test_bit(written_before(insts[k]), frame_slot[v]);
                };
                // An inlined append's collecting path materializes its
                // frames and ends the activation (inlined_helper, in both
                // executors). Only its noncollecting path can reuse a
                // field value or its entry pointer. Require the owner in
                // the saved frames, and check every other point as usual.
                const auto retained = [&](std::uint32_t v) {
                    if (held(v)) return true;
                    if (in.op != Op::Append || f_.states[in.state].caller >= f_.states.size()) return false;
                    const auto& load = f_.insts[v];
                    if (load.op != Op::LoadField || load.operands[0] >= f_.insts.size()) return false;
                    const auto& lookup = f_.insts[load.operands[0]];
                    const auto base = lookup.operands[0];
                    return lookup.op == Op::Lookup && lookup.imm == 0 && base < f_.insts.size() &&
                           f_.insts[base].type.type == Type::Ref && held(base);
                };
                for (const auto v : after) {
                    if (retained(v)) continue;
                    fail("V7", "reference " + at(v) + " is live across " + at(insts[k]) +
                                   " but no frame holds it");
                }
                // V6 also covers an entry whose handle is never read again.
                for (const auto pointer : entries_after) {
                    const auto handle = f_.insts[pointer].operands[0];
                    if (handle != none && handle < f_.insts.size() && f_.insts[handle].type.type == Type::Ref &&
                        (!is_ref(f_.insts[handle]) || retained(handle))) {
                        continue;
                    }
                    fail("V6", "pointer %" + std::to_string(pointer) + " is live across " + at(insts[k]) +
                                   " but no frame holds its handle");
                }
            }
        }
    }

    // --- V13: loops that run against a bound ----------------------------------------------
    //
    // A BudgetHeld is a Budget nothing tests. It holds because of the loop
    // around it (tier3_chunk.cpp), and this rule checks every part of that
    // argument on the graph as it is, with nothing taken from the pass:
    //
    //   H:  i, b phis; ...; branch i < b -> HT, X
    //   HT: budgetheld C K #W; jump T
    //   X:  budget C K #P; l = loopbound C K i n #P s; branch (i < n or i <= n) -> XT, out
    //   XT: jump T
    //   T:  b' = phi(HT: b, XT: l)
    //
    // 1. The bound H tests is the one X last gave: b is b' on every back edge,
    //    and b' is b or l. From outside, b is i's own entry value, so the first
    //    arrival fails i < b and goes to X, where the Budget is.
    // 2. i grows by one on every back edge and wraps nowhere below the bound.
    //    XT runs only where X's test holds, so n - i there is the distance to
    //    the limit in the test's order, and l = i + min(n - i, m): after X at
    //    most min(n - i, m) - 1 arrivals find i < b, which is m - 1 turns
    //    through HT, each a run of at most W blocks from HT (V8).
    // 3. m = 1 + ((room - C - K - P) >> s) with 2^s >= W and P >= W (V8: P
    //    covers through XT what W covers from HT), so the j-th of those turns
    //    starts with C + K + W at most the C + K at X plus P + j * W, within
    //    the room.
    // 4. Nothing in the loop but its CounterAdds moves C, the kernel steps or
    //    the room, and H does nothing a second run of its image block from the
    //    start would repeat (X's Budget deoptimizes to the head's state).

    static bool leaves_chunk(Op op) {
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

    void chunks() {
        const auto n = f_.blocks.size();
        std::vector<std::uint8_t> shown(n, 0);
        for (std::uint32_t x = 0; x < n; ++x) {
            if (!reachable(x)) continue;
            for (const auto id : f_.blocks[x].insts) {
                if (f_.insts[id].op != Op::LoopBound) continue;
                const auto why = chunk(x, id, shown);
                if (!why.empty()) fail("V13", at(id) + ": " + why);
            }
        }
        for (std::uint32_t b = 0; b < n; ++b) {
            if (!reachable(b)) continue;
            const auto& insts = f_.blocks[b].insts;
            for (std::size_t k = 0; k < insts.size(); ++k) {
                if (f_.insts[insts[k]].op != Op::BudgetHeld) continue;
                if (k != 0 || !shown[b]) fail("V13", at(insts[k]) + " is not the held Budget of a loop with a bound");
            }
        }
    }

    // Why the LoopBound `l` of block `x` does not show its loop's BudgetHeld
    // to hold; empty when it does (and the BudgetHeld's block is marked).
    std::string chunk(std::uint32_t x, std::uint32_t l, std::vector<std::uint8_t>& shown) const {
        const auto ok = [&](std::uint32_t v) { return v != none && v < f_.insts.size() && block_of_[v] != none; };
        // X, the block of l.
        const auto& bx = f_.blocks[x];
        const auto& lb = f_.insts[l];
        if (bx.preds.size() != 1 || bx.succs.size() != 2 || bx.insts.size() < 3) return "its block is not a loop's checking block";
        const auto budget_id = bx.insts.front();
        const auto& budget = f_.insts[budget_id];
        const auto& branch_x = f_.insts[bx.insts.back()];
        if (budget.op != Op::Budget || branch_x.op != Op::Branch) return "its block does not start with a Budget and end with a branch";
        for (std::size_t k = 1; k + 1 < bx.insts.size(); ++k) {
            const auto& in = f_.insts[bx.insts[k]];
            if (bx.insts[k] != l && (in.op != Op::Lift || in.state != none)) return "its block holds more than the loop's test";
        }
        if (lb.operands[0] != budget.operands[0] || lb.operands[1] != budget.operands[1] || lb.imm != budget.imm) {
            return "it does not take its block's Budget";
        }
        if (lb.aux < 1 || lb.aux > 62) return "its shift is out of range";
        const auto i = lb.operands[2];
        const auto limit = lb.operands[3];
        const auto width = lb.lifted.width;
        if (!ok(i) || !ok(limit) || width == 0 || width > 64) return "it has no counter and limit";
        if (!ok(branch_x.operands[0])) return "its block branches on nothing";
        const auto& test = f_.insts[branch_x.operands[0]];
        if (test.op != Op::Lift || (test.lifted.op != lift::Opcode::Less && test.lifted.op != lift::Opcode::LessEqual) ||
            test.operands[0] != i || test.operands[1] != limit || test.lifted.width != width ||
            test.lifted.is_signed != lb.lifted.is_signed || test.lifted.op != lb.lifted.op) {
            return "its block does not branch on its counter against its limit";
        }
        // H.
        const auto h = bx.preds[0];
        const auto& bh = f_.blocks[h];
        if (bh.succs.size() != 2 || bh.succs[1] != x || bh.succs[0] == x) return "the head does not go to it on a failed test";
        const auto ht = bh.succs[0];
        const auto xt = bx.succs[0];
        const auto& branch_h = f_.insts[bh.insts.back()];
        if (branch_h.op != Op::Branch || !ok(branch_h.operands[0])) return "the head does not end with a branch";
        const auto& below = f_.insts[branch_h.operands[0]];
        if (below.op != Op::Lift || below.lifted.op != lift::Opcode::Less || below.lifted.width != width ||
            below.lifted.is_signed != lb.lifted.is_signed || below.operands[0] != i || !ok(below.operands[1])) {
            return "the head does not test the counter against a bound";
        }
        const auto b = below.operands[1];
        const auto& counter = f_.insts[i];
        const auto& bound = f_.insts[b];
        if (counter.op != Op::Phi || bound.op != Op::Phi || block_of_[i] != h || block_of_[b] != h) {
            return "the counter and the bound are not phis of the head";
        }
        if (counter.type.type != Type::Int || counter.type.width != width || !(bound.type == counter.type) ||
            !(lb.type == counter.type) || f_.insts[limit].type.type != Type::Int || f_.insts[limit].type.width > width) {
            return "the counter, the bound and the limit do not have the test's width";
        }
        if (counter.count != bh.preds.size() || bound.count != bh.preds.size()) return "a phi of the head is malformed";
        // 4: a second run of the head's image block repeats nothing.
        for (const auto id : bh.insts) {
            const auto& in = f_.insts[id];
            if (effect(in) || in.op == Op::CounterAdd || leaves_chunk(in.op)) return "the head does more than test";
        }
        if (budget.state == none || budget.state >= f_.states.size() || f_.states[budget.state].block != bh.origin_block ||
            f_.states[budget.state].function != bh.origin_function) {
            return "its Budget does not deoptimize to the head";
        }
        // HT, XT and T.
        if (ht >= f_.blocks.size() || xt >= f_.blocks.size()) return "a successor is missing";
        const auto& bht = f_.blocks[ht];
        const auto& bxt = f_.blocks[xt];
        if (bht.preds.size() != 1 || bht.succs.size() != 1 || bht.insts.size() != 2 ||
            f_.insts[bht.insts[0]].op != Op::BudgetHeld || f_.insts[bht.insts[1]].op != Op::Jump) {
            return "the head's successor is not a held Budget and a jump";
        }
        const auto& held = f_.insts[bht.insts[0]];
        if (held.operands[0] != budget.operands[0] || held.operands[1] != budget.operands[1]) {
            return "the held Budget does not take the Budget's counters";
        }
        if (lb.aux < 63 && (std::uint64_t{1} << lb.aux) < held.imm) return "a turn of the loop does not fit its shift";
        if (budget.imm < held.imm) return "the Budget does not cover a turn of the loop";
        if (bxt.preds.size() != 1 || bxt.succs.size() != 1 || bxt.insts.size() != 1 || f_.insts[bxt.insts[0]].op != Op::Jump) {
            return "its block's successor is not a jump";
        }
        const auto t = bht.succs[0];
        const auto& bt = f_.blocks[t];
        if (bxt.succs[0] != t || bt.preds.size() != 2 || t == h || t == x) return "the two paths do not join";
        const auto from_ht = bt.preds[0] == ht ? 0U : 1U;
        if (bt.preds[from_ht] != ht || bt.preds[1 - from_ht] != xt) return "the two paths do not join";
        // The loop: the blocks that reach a back edge of H.
        std::vector<std::uint8_t> in_loop(f_.blocks.size(), 0);
        in_loop[h] = 1;
        std::vector<std::uint32_t> work;
        bool back = false;
        for (std::uint32_t k = 0; k < bh.preds.size(); ++k) {
            const auto p = bh.preds[k];
            if (!reachable(p)) return "the head has a predecessor nothing reaches";
            if (!dominates(h, p)) {
                // 1: from outside the bound is the counter.
                if (f_.extras[bound.extra + k] != f_.extras[counter.extra + k]) return "an entry gives the bound another value than the counter";
                continue;
            }
            back = true;
            // 1: on a back edge the bound is T's phi of b and l.
            const auto joined = f_.extras[bound.extra + k];
            if (!ok(joined) || f_.insts[joined].op != Op::Phi || block_of_[joined] != t || f_.insts[joined].count != 2 ||
                f_.extras[f_.insts[joined].extra + from_ht] != b || f_.extras[f_.insts[joined].extra + 1 - from_ht] != l) {
                return "a back edge gives the bound another value than the last one";
            }
            // 2: and the counter is one more.
            const auto next = f_.extras[counter.extra + k];
            if (!ok(next)) return "a back edge gives the counter nothing";
            const auto& add = f_.insts[next];
            if (add.op != Op::Lift || add.operands[0] != i || !ok(add.operands[1]) || add.lifted.width != width ||
                f_.insts[add.operands[1]].op != Op::Const || f_.insts[add.operands[1]].imm != 1) {
                return "a back edge does not add one to the counter";
            }
            if (test.lifted.op == lift::Opcode::Less) {
                if (add.lifted.op != lift::Opcode::Add && add.lifted.op != lift::Opcode::AddWrapping) {
                    return "a back edge does not add one to the counter";
                }
            } else if (add.lifted.op != lift::Opcode::Add || (add.flags & Checked) == 0 || add.state == none ||
                       add.lifted.is_signed != test.lifted.is_signed) {
                return "a loop that runs at its limit adds to the counter without the check of its order";
            }
            if (!in_loop[p]) {
                in_loop[p] = 1;
                work.push_back(p);
            }
        }
        if (!back) return "the head has no back edge";
        while (!work.empty()) {
            const auto q = work.back();
            work.pop_back();
            for (const auto p : f_.blocks[q].preds) {
                if (!reachable(p)) continue;
                if (!dominates(h, p)) return "the loop is entered past its head";
                if (!in_loop[p]) {
                    in_loop[p] = 1;
                    work.push_back(p);
                }
            }
        }
        // 4.
        for (std::uint32_t q = 0; q < f_.blocks.size(); ++q) {
            if (!in_loop[q]) continue;
            for (const auto id : f_.blocks[q].insts) {
                if (id == budget_id || id == l || id == bht.insts[0]) continue;
                if (leaves_chunk(f_.insts[id].op)) {
                    return "the loop holds %" + std::to_string(id) + " (" + name_of(f_.insts[id].op) + ")";
                }
            }
        }
        shown[ht] = 1;
        return {};
    }

    // --- V8: budgets --------------------------------------------------------------------

    void budgets() {
        const bool tasks = task_variant(f_.variant);
        const auto n = f_.blocks.size();
        std::vector<std::uint64_t> weight(n, 0);
        std::vector<std::uint8_t> starts(n, 0);
        for (std::uint32_t b = 0; b < n; ++b) {
            for (const auto id : f_.blocks[b].insts) {
                const auto& in = f_.insts[id];
                if (in.op == Op::CounterAdd) weight[b] += in.imm;
                if (in.op == Op::Return) weight[b] += 1;
            }
            for (const auto id : f_.blocks[b].insts) {
                if (f_.insts[id].op == Op::Phi) continue;
                // A BudgetHeld ends a run as a Budget does; V13 shows that
                // it holds.
                starts[b] = f_.insts[id].op == Op::Budget || f_.insts[id].op == Op::BudgetHeld;
                break;
            }
        }
        // A cycle through no Budget block: removing the Budget blocks must leave no cycle.
        std::vector<std::uint8_t> state(n, 0);
        std::vector<std::uint64_t> longest(n, 0);
        bool cycle = false;
        for (std::uint32_t root = 0; root < n; ++root) {
            if (state[root] != 0 || !reachable(root)) continue;
            std::vector<std::pair<std::uint32_t, std::size_t>> stack{{root, 0}};
            state[root] = 1;
            while (!stack.empty()) {
                auto& [b, next] = stack.back();
                const auto& succs = f_.blocks[b].succs;
                if (next == succs.size()) {
                    std::uint64_t best = 0;
                    for (const auto s : succs) {
                        if (starts[s] || state[s] != 2) continue;
                        best = tasks ? packed::larger(best, longest[s]) : std::max(best, longest[s]);
                    }
                    longest[b] = tasks ? packed::run(weight[b], best) : weight[b] + best;
                    state[b] = 2;
                    stack.pop_back();
                    continue;
                }
                const auto s = succs[next++];
                if (starts[s]) continue;
                if (state[s] == 1) cycle = true;
                else if (state[s] == 0) {
                    state[s] = 1;
                    stack.emplace_back(s, 0);
                }
            }
        }
        if (cycle) fail("V8", "a cycle of the control-flow graph has no Budget");
        // No Budget before it covers the steps an operation charges itself:
        // the next one comes before the next counted block.
        for (std::uint32_t b = 0; b < n; ++b) {
            if (!reachable(b)) continue;
            const auto& insts = f_.blocks[b].insts;
            for (std::size_t i = 0; i < insts.size(); ++i) {
                if (!charges_own_steps(f_, f_.insts[insts[i]])) continue;
                bool counted = false;
                bool checked = false;
                for (std::size_t j = i + 1; j < insts.size() && !counted && !checked; ++j) {
                    const auto op = f_.insts[insts[j]].op;
                    counted = op == Op::CounterAdd || op == Op::Return;
                    checked = op == Op::Budget || op == Op::BudgetHeld;
                }
                if (!checked) {
                    for (const auto s : f_.blocks[b].succs) counted = counted || (!starts[s] && longest[s] != 0);
                }
                if (counted) fail("V8", at(insts[i]) + " charges steps, and a block after it is counted before a Budget");
            }
        }
        for (std::uint32_t b = 0; b < n; ++b) {
            if (!reachable(b)) continue;
            for (const auto id : f_.blocks[b].insts) {
                const auto& in = f_.insts[id];
                const auto short_of = [&](std::uint64_t p) {
                    return tasks ? packed::larger(p, longest[b]) != p : p < longest[b];
                };
                if (((tasks && in.op == Op::TextKernel) || in.op == Op::PureKernel || in.op == Op::TextRun) && short_of(in.aux)) {
                    fail("V8", at(id) + " covers less than the longest run to the next Budget");
                }
                if ((in.op == Op::Budget || in.op == Op::BudgetHeld) && short_of(in.imm)) {
                    fail("V8", at(id) + " covers " + std::to_string(in.imm) + " blocks, the longest run to the next Budget is " +
                                   std::to_string(longest[b]));
                }
            }
        }
    }

    // --- V14: the cells of inlined frames ---------------------------------------------------
    //
    // In the Tasks variant the live cells hold those of every frame that a
    // deoptimization would leave on the stack. So on every path from an entry
    // the FrameEnters less the FrameLeaves come to the cells of the inlined
    // frames of each state the path reaches, and to nothing at a Return.
    // Other variants have neither op. A FrameEnter without Charged stands
    // before a call that is not inlined yet, and charges nothing.
    void frame_cells() {
        const auto n = f_.blocks.size();
        constexpr auto unseen = ~std::uint64_t{0};
        std::vector<std::uint64_t> at_start(n, unseen);
        std::vector<std::uint32_t> work;
        for (const auto& entry : f_.entries) {
            at_start[entry.ir_block] = 0;
            work.push_back(entry.ir_block);
        }
        while (!work.empty()) {
            const auto b = work.back();
            work.pop_back();
            auto cells = at_start[b];
            for (const auto id : f_.blocks[b].insts) {
                const auto& in = f_.insts[id];
                if ((in.op == Op::FrameEnter || in.op == Op::FrameLeave) && !task_variant(f_.variant)) {
                    fail("V14", at(id) + " accounts for cells in a run without tasks");
                }
                if (task_variant(f_.variant) && in.state != none && in.state < f_.states.size()) {
                    std::uint64_t held = 0;
                    std::uint32_t depth = 0;
                    for (auto s = in.state; f_.states[s].caller != none && ++depth <= 64; s = f_.states[s].caller) {
                        const auto function = f_.states[s].function;
                        if (function < image_.functions.size()) held += 1 + image_.functions[function].frame_types.size();
                        if (f_.states[s].caller >= f_.states.size()) break;
                    }
                    if (held != cells) {
                        fail("V14", at(id) + " has inlined frames of " + std::to_string(held) + " cells where " +
                                        std::to_string(cells) + " are counted");
                    }
                }
                if (in.op == Op::FrameEnter && (in.flags & Charged) != 0) cells += in.imm;
                if (in.op == Op::FrameLeave) {
                    if (in.imm > cells) fail("V14", at(id) + " takes off cells that no frame has");
                    cells -= std::min(cells, in.imm);
                }
            }
            for (const auto s : f_.blocks[b].succs) {
                if (at_start[s] == unseen) {
                    at_start[s] = cells;
                    work.push_back(s);
                } else if (at_start[s] != cells) {
                    fail("V14", "block " + std::to_string(s) + " is reached with " + std::to_string(cells) + " and " +
                                    std::to_string(at_start[s]) + " cells of inlined frames");
                }
            }
        }
    }

    // --- V9: floats ---------------------------------------------------------------------------

    // Every operand a use reads as bits is the reference's bits (design 7.2):
    // a deferred value only where the use reads any NaN of its format as the
    // reference's NaN, and a frame state names only values whose frame write
    // gives the reference's bits, canonicalizing exactly the deferred ones.
    void floats() {
        unsettled_stores();
        // Only a Deferred op makes a value of a class but the exact ones
        // (tier3_float.cpp, transfer). Without one every use may read every
        // value, no entry has a slot to check, and only a frame write that
        // canonicalizes a value anyway would be wrong.
        if (std::none_of(f_.insts.begin(), f_.insts.end(), [](const Inst& in) { return (in.flags & Deferred) != 0; }) &&
            std::all_of(f_.frame_canon.begin(), f_.frame_canon.end(), [](std::uint8_t bits) { return bits == 0; })) {
            return;
        }
        const auto classes = detail::nan_classes(f_);
        clean_entries(classes);
        const auto name = [](detail::NanClass c) {
            switch (c) {
            case detail::NanClass::Clean: return "clean";
            case detail::NanClass::Clean32: return "clean binary32";
            case detail::NanClass::Clean64: return "clean binary64";
            case detail::NanClass::Exact: return "exact";
            case detail::NanClass::Deferred32: return "deferred binary32";
            case detail::NanClass::Deferred64: return "deferred binary64";
            case detail::NanClass::Mixed32: return "a mix of binary32 NaNs";
            case detail::NanClass::Mixed64: return "a mix of binary64 NaNs";
            case detail::NanClass::Mixed: return "a mix of NaNs";
            }
            return "?";
        };
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (block_of_[id] == none || !reachable(block_of_[id])) continue;
            if ((in.flags & Deferred) != 0 && !((in.op == Op::Lift && float_arithmetic(in.lifted)) || in.op == Op::Sqrt)) {
                fail("V9", at(id) + " is Deferred but is no float arithmetic or Sqrt");
            }
            if (in.op != Op::Phi) {
                detail::for_each_operand_position(in, [&](unsigned position) {
                    const auto v = detail::operand_value(f_, in, position);
                    if (v >= classes.size()) return;
                    const auto c = classes[v];
                    const auto use = detail::bits_use(f_, in, position);
                    const bool readable =
                        detail::exact(c) || use == detail::BitsUse::Propagating ||
                        (use == detail::BitsUse::Insensitive32 &&
                         (c == detail::NanClass::Deferred32 || c == detail::NanClass::Mixed32)) ||
                        (use == detail::BitsUse::Insensitive64 &&
                         (c == detail::NanClass::Deferred64 || c == detail::NanClass::Mixed64));
                    if (!readable) {
                        fail("V9", at(id) + " reads the bits of %" + std::to_string(v) + ", which is " + name(c));
                    }
                });
            }
            if (in.state == none) continue;
            for (auto s = in.state; s != none && s < f_.states.size(); s = f_.states[s].caller) {
                const auto& state = f_.states[s];
                const auto check = [&](std::uint32_t v) {
                    if (v >= classes.size()) return;
                    const auto c = classes[v];
                    const auto wanted = detail::nan_format(c);
                    const unsigned canon = v < f_.frame_canon.size() ? f_.frame_canon[v] : 0U;
                    if (c == detail::NanClass::Mixed32 || c == detail::NanClass::Mixed64 || c == detail::NanClass::Mixed) {
                        fail("V9", at(id) + " has a frame state naming %" + std::to_string(v) + ", which is " + name(c));
                    } else if (canon != wanted) {
                        fail("V9", at(id) + " has a frame state naming %" + std::to_string(v) + ", which is " + name(c) +
                                       ", but its frame write canonicalizes it in " + std::to_string(canon) + " bits");
                    }
                };
                for (const auto& slot : state.slots) {
                    if (slot.kind == StateSlot::Kind::Value) check(static_cast<std::uint32_t>(slot.value));
                }
                for (const auto& flag : state.flags) {
                    if (flag.kind == StateFlag::Kind::Value) check(flag.value);
                }
            }
        }
    }

    // An Unsettled store leaves a NaN that is not the reference's in its cell
    // until the one Canon that names it. On the only way from the store to it
    // nothing leaves the code, writes a cell or reads one but as a float whose
    // bits no use sees.
    void unsettled_stores() {
        std::map<std::uint32_t, std::uint32_t> settled_by;
        std::vector<std::uint32_t> open;
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (block_of_[id] == none || !reachable(block_of_[id])) continue;
            if ((in.flags & Unsettled) != 0) open.push_back(id);
            if (in.op == Op::Canon && in.aux != none) {
                if (in.aux >= f_.insts.size() || (f_.insts[in.aux].flags & Unsettled) == 0) {
                    fail("V9", at(id) + " settles %" + std::to_string(in.aux) + ", which is no Unsettled store");
                } else if (!settled_by.emplace(in.aux, id).second) {
                    fail("V9", at(id) + " settles %" + std::to_string(in.aux) + " again");
                }
            }
        }
        if (open.empty()) return;
        const auto seen = detail::seen_nans(f_);
        for (const auto id : open) {
            const auto& in = f_.insts[id];
            if (!detail::joins_stores(f_.variant) || !detail::may_be_unsettled(f_, in)) {
                fail("V9", at(id) + " is Unsettled but cannot be made again");
                continue;
            }
            const auto found = settled_by.find(id);
            if (found == settled_by.end()) {
                fail("V9", at(id) + " is Unsettled and no Canon settles it");
                continue;
            }
            const auto canon = found->second;
            if (f_.insts[canon].type != f_.insts[in.operands[detail::stored_position(in)]].type) {
                fail("V9", at(canon) + " settles a store of another format");
            }
            auto block = block_of_[id];
            const auto& insts = f_.blocks[block].insts;
            auto j = static_cast<std::size_t>(std::find(insts.begin(), insts.end(), id) - insts.begin()) + 1;
            for (std::size_t walked = 0;; ++j) {
                if (j == f_.blocks[block].insts.size()) {
                    const auto& succs = f_.blocks[block].succs;
                    if (succs.size() != 1 || f_.blocks[succs[0]].preds.size() != 1 || f_.blocks[succs[0]].entry != none ||
                        ++walked > f_.blocks.size()) {
                        fail("V9", at(id) + " is Unsettled where its Canon does not follow on the only way");
                        break;
                    }
                    block = succs[0];
                    j = 0;
                }
                const auto next = f_.blocks[block].insts[j];
                if (next == canon) break;
                const auto kind = detail::between_stores(f_.insts[next]);
                if (kind == detail::Between::Keeps || (kind == detail::Between::Reads && seen[next] == 0)) continue;
                fail("V9", at(next) + " stands between the Unsettled store %" + std::to_string(id) + " and its Canon");
                break;
            }
        }
    }

    // The entries check every float slot whose value the classes take as
    // clean where it joins a deferred value.
    void clean_entries(const std::vector<detail::NanClass>& classes) {
        const auto needed = detail::clean_slots_needed(f_, classes);
        for (std::uint32_t e = 0; e < needed.size(); ++e) {
            for (const auto slot : needed[e]) {
                const bool have = e < f_.clean_slots.size() &&
                                  std::find(f_.clean_slots[e].begin(), f_.clean_slots[e].end(), slot) != f_.clean_slots[e].end();
                if (!have) {
                    fail("V9", "entry " + std::to_string(e) + " does not check that slot " + std::to_string(slot) +
                                   " holds no NaN but the canonical one, which a deferred phi takes as clean");
                }
            }
        }
    }

    static bool float_arithmetic(const lift::Instruction& l) {
        return (l.op == lift::Opcode::FloatAdd || l.op == lift::Opcode::FloatSubtract ||
                l.op == lift::Opcode::FloatMultiply || l.op == lift::Opcode::FloatDivide) &&
               (l.format == lift::FloatType::Binary32 || l.format == lift::FloatType::Binary64);
    }

    // --- V10: each element access records its bounds proof -----------------------------------
    //
    // A LoadElement, StoreElement or Widen names the CheckIndex that compares its index with the
    // length of the entry it accesses (detail::bounds_check_covers), or the preheader Guard that
    // bounds an index by that entry's length, or carries BoundsProven: the range pass removed the
    // check that covered it, which it does only for a check that covers every access naming it.
    // An op whose checked arithmetic a guard replaced names that Guard. The check or guard
    // dominates the op, and no path from it to an element access passes an op that may change
    // the entry's length (detail::changes_lengths). A NotEqual that names a Guard says which of
    // its operands is the loop's variable, and how it counts (Inst::guard): not_equal_order.

    void guards() {
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (block_of_[id] == none || !reachable(block_of_[id])) continue;
            const bool element = in.op == Op::LoadElement || in.op == Op::StoreElement || in.op == Op::Widen;
            if ((in.flags & BoundsProven) != 0 && !element) fail("V10", at(id) + " claims a bounds proof but is no element access");
            if (in.guard == none) {
                if (element && (in.flags & BoundsProven) == 0) fail("V10", at(id) + " has no index check or bounds proof");
                continue;
            }
            if (in.guard >= f_.insts.size() || block_of_[in.guard] == none) {
                fail("V10", at(id) + " names a missing guard");
                continue;
            }
            const auto& check = f_.insts[in.guard];
            const bool proven = element && (in.flags & BoundsProven) != 0;
            if (proven ? check.op != Op::LoadLength : check.op != Op::Guard && (!element || check.op != Op::CheckIndex)) {
                fail("V10", at(id) + " names an invalid guard");
                continue;
            }
            if (element && check.op == Op::CheckIndex && !detail::bounds_check_covers(f_, in, in.guard)) {
                fail("V10", at(id) + " names the bounds check %" + std::to_string(in.guard) +
                                ", which compares another index or another entry's length");
            }
            if (element && check.op == Op::Guard && !detail::guard_bounds_entry(f_, in, in.guard)) {
                fail("V10", at(id) + " names the guard %" + std::to_string(in.guard) +
                                ", which does not bound an index by the length of the entry it accesses");
            }
            if (!available(in.guard, block_of_[id], position_[id])) {
                fail("V10", at(id) + " is not dominated by the guard that covers it");
                continue;
            }
            // Other arithmetic can name such a guard too, as one it does not move in front of.
            const bool index = in.op == Op::Lift && in.lifted.op == lift::Opcode::Index && (in.flags & SumBound) != 0;
            if (check.op == Op::Guard && ((element && (check.flags & SumBound) != 0) || index)) {
                const auto wrong = sum_bound(id);
                if (!wrong.empty()) fail("V19", at(id) + " " + wrong);
            }
            if (proven && in.op != Op::Widen && !detail::same_entry(f_, detail::element_entry(f_, in), check.operands[0])) {
                fail("V10", at(id) + " names the length %" + std::to_string(in.guard) + " of another entry");
            }
            if (in.op == Op::Lift && in.lifted.op == lift::Opcode::NotEqual) {
                const auto wrong = not_equal_order(in);
                if (!wrong.empty()) fail("V10", at(id) + " " + wrong);
            }
            if (element) {
                const auto change = change_between(in.guard, block_of_[id], position_[id], detail::changes_lengths,
                                                   checked_length(in.guard));
                if (change != none) {
                    fail("V10", at(id) + " is reached from its check %" + std::to_string(in.guard) + " through %" +
                                    std::to_string(change) + ", which may change the entry's length");
                }
            }
        }
    }

    // --- V19: a subscript that is a sum lies in the list on every turn ---------------------------
    //
    // An access of a loop can name guards in front of it (SumBound) that compare the least and the
    // greatest value of its subscript, and so can the Index op that makes the subscript, whose own
    // check they replace (SumBound on it as well). The rule makes those two values again from the access: the
    // subscript as a sum of constants, values from in front of the guard, and phis of one loop
    // head. Such a phi steps by constants one way only, and a test between the head and the access,
    // which every way round the loop passes, keeps it from passing a limit. Its first and its last
    // value are then the ends of what it takes, and the sum is over the integers: the guards have
    // to show that it is at least 0, that it fits the 32 bits the loop computes it in, that it is
    // below the length, and that a step on from the last value does not wrap.

    struct Sum {
        std::map<std::uint32_t, std::int64_t> terms;
        std::int64_t constant = 0;
        void add(std::uint32_t v, std::int64_t factor) {
            if ((terms[v] += factor) == 0) terms.erase(v);
        }
    };

    // Adds `factor` times `v`, `width` bits wide, to `sum`. In 64 bits the values are 32-bit ones
    // made wider; in 32 bits those that `whole` takes as they are.
    template <typename Whole>
    bool add_to_sum(Sum& sum, std::uint32_t v, std::int64_t factor, unsigned width, Whole whole, unsigned depth = 0) const {
        constexpr std::int64_t most = std::int64_t{1} << 40;
        if (v >= f_.insts.size() || depth > 16 || factor > most || factor < -most) return false;
        const auto& in = f_.insts[v];
        if (in.op == Op::Const) {
            const auto value = width == 64 ? static_cast<std::int64_t>(in.imm) : std::int64_t{static_cast<std::int32_t>(in.imm)};
            const auto total = sum.constant + Int128{factor} * value;
            if (total > most || total < -most) return false;
            sum.constant = static_cast<std::int64_t>(total);
            return true;
        }
        if (whole(v)) {
            sum.add(v, factor);
            return true;
        }
        if (in.op != Op::Lift || in.lifted.width != (width == 64 && in.lifted.op == lift::Opcode::ConvertInteger ? 32 : width)) return false;
        const auto next = [&](unsigned side, std::int64_t by) {
            return add_to_sum(sum, in.operands[side], by, width, whole, depth + 1);
        };
        switch (in.lifted.op) {
        case lift::Opcode::ConvertInteger:
            if (width != 64 || in.lifted.to_width != 64 || !in.lifted.is_signed || in.operands[0] >= f_.insts.size()) return false;
            sum.add(in.operands[0], factor);
            return true;
        case lift::Opcode::Add:
        case lift::Opcode::AddWrapping: return next(0, factor) && next(1, factor);
        case lift::Opcode::Subtract:
        case lift::Opcode::SubtractWrapping: return next(0, factor) && next(1, -factor);
        case lift::Opcode::Multiply:
            for (unsigned side = 0; side < 2; ++side) {
                Sum scale;
                if (in.operands[side] >= f_.insts.size() || f_.insts[in.operands[side]].op != Op::Const) continue;
                if (!add_to_sum(scale, in.operands[side], 1, width, whole) || scale.constant > (1 << 20) || scale.constant < -(1 << 20)) return false;
                return next(1 - side, factor * scale.constant);
            }
            return false;
        default: return false;
        }
    }

    // Whether `value`, which goes round a loop, is its variable `v` and a constant that counts the
    // way `step` does, 0 for either way. Where ways round have been joined it is a phi of such
    // values: what a phi holds came in from outside the phis it takes its values from. `step`
    // becomes the farthest of the steps.
    bool steps_by(std::uint32_t value, std::uint32_t v, std::int64_t& step) const {
        std::vector<std::uint32_t> values{value};
        for (std::size_t next = 0; next < values.size(); ++next) {
            if (values[next] >= f_.insts.size() || values[next] == v) return false;
            const auto& in = f_.insts[values[next]];
            if (in.op == Op::Phi) {
                for (std::uint32_t k = 0; k < in.count; ++k) {
                    const auto from = f_.extras[in.extra + k];
                    if (std::ranges::find(values, from) == values.end()) values.push_back(from);
                }
                continue;
            }
            Sum by;
            if (in.op != Op::Lift || !add_to_sum(by, values[next], 1, 32, [v](std::uint32_t w) { return w == v; }) ||
                by.terms != std::map<std::uint32_t, std::int64_t>{{v, 1}} || by.constant == 0 ||
                (step != 0 && (by.constant > 0) != (step > 0))) return false;
            step = by.constant > 0 ? std::max(step, by.constant) : std::min(step, by.constant);
        }
        return true;
    }

    // What a guard compares: its terms, without a constant, are at most (`below`) or at least
    // `limit`.
    struct End {
        std::uint32_t guard = none;
        bool below = false;
        std::map<std::uint32_t, std::int64_t> terms;
        std::int64_t limit = 0;
    };
    mutable std::vector<End> ends_;
    mutable bool ends_read_ = false;

    // Reads each such guard of the function once: every access asks for several of them.
    void read_ends() const {
        ends_read_ = true;
        for (std::uint32_t g = 0; g < f_.insts.size(); ++g) {
            const auto& guard = f_.insts[g];
            if (guard.op != Op::Guard || (guard.flags & SumBound) == 0 || block_of_[g] == none) continue;
            const auto& test = f_.insts[guard.operands[0]];
            if (test.op != Op::Lift || test.lifted.width != 64 || !test.lifted.is_signed) continue;
            const bool below = test.lifted.op == lift::Opcode::LessEqual;
            if (!below && test.lifted.op != lift::Opcode::GreaterEqual) continue;
            Sum left, right;
            const auto no = [](std::uint32_t) { return false; };
            if (!add_to_sum(left, test.operands[0], 1, 64, no) || !add_to_sum(right, test.operands[1], 1, 64, no) ||
                !right.terms.empty()) continue;
            ends_.push_back({g, below, std::move(left.terms), right.constant - left.constant});
        }
    }

    // Whether a guard in front of the access shows `sum` to be at least (`below` false) or at most
    // (`below` true) `limit`.
    bool shown(const Sum& sum, bool below, std::int64_t limit, std::uint32_t block, std::size_t position) const {
        if (sum.terms.empty()) return below ? sum.constant <= limit : sum.constant >= limit;
        if (!ends_read_) read_ends();
        for (const auto& end : ends_) {
            if (end.below != below || end.terms != sum.terms || !available(end.guard, block, position)) continue;
            const auto known = end.limit + sum.constant;
            if (below ? known <= limit : known >= limit) return true;
        }
        return false;
    }

    // A limit that a value is below (`up`) or above, and whether it can reach it.
    struct Limit {
        std::uint32_t value = none;
        bool reached = false;
        bool operator==(const Limit&) const = default;
    };

    // The limits that tests keep `v` from passing wherever the edge `from` -> `to` is taken, the
    // nearest first. With `from` none: wherever `to` is reached, by tests that every one of `ways`
    // passes as well.
    std::vector<Limit> limits_of(std::uint32_t v, bool up, std::uint32_t from, std::uint32_t to, std::uint32_t guard,
                                 const std::vector<std::uint32_t>& ways = {}) const {
        std::vector<std::pair<std::uint32_t, Limit>> found;
        const auto edge = [&](std::uint32_t p, std::uint32_t b, std::uint32_t order) {
            const auto& succs = f_.blocks[p].succs;
            const auto& branch = f_.insts[f_.blocks[p].insts.back()];
            if (branch.op != Op::Branch || succs.size() != 2 || succs[0] == succs[1]) return;
            const auto& test = f_.insts[branch.operands[0]];
            if (test.op != Op::Lift || test.lifted.width != 32 || !test.lifted.is_signed) return;
            const bool less = test.lifted.op == lift::Opcode::Less || test.lifted.op == lift::Opcode::LessEqual;
            const bool more = test.lifted.op == lift::Opcode::Greater || test.lifted.op == lift::Opcode::GreaterEqual;
            if (!less && !more) return;
            const bool equal = test.lifted.op == lift::Opcode::LessEqual || test.lifted.op == lift::Opcode::GreaterEqual;
            const bool taken = succs[0] == b;
            for (unsigned side = 0; side < 2; ++side) {
                const auto limit = test.operands[1 - side];
                if (test.operands[side] != v || limit >= f_.insts.size()) continue;
                if (((less == (side == 0)) == taken) != up) continue;
                if (f_.insts[limit].op != Op::Const && !available(limit, block_of_[guard], position_[guard])) continue;
                found.push_back({order, {limit, equal == taken}});
            }
        };
        if (from != none) edge(from, to, UINT32_MAX);
        const auto last = from == none ? to : from;
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            if (f_.blocks[b].preds.size() == 1 && dominates(b, last) &&
                std::ranges::all_of(ways, [&](auto way) { return dominates(b, way); })) edge(f_.blocks[b].preds.front(), b, preorder_[b]);
        }
        std::ranges::stable_sort(found, std::greater{}, [](const auto& one) { return one.first; });
        std::vector<Limit> limits;
        for (const auto& one : found) limits.push_back(one.second);
        return limits;
    }

    // The limits that `phi` does not pass in `block` on any turn that gets there, nor on a turn
    // that goes on: by tests between the head and `block` that every way round passes too, or by
    // the same test of what the phi gets on every way into the head. Two constants need no test.
    std::vector<Limit> limits_in(std::uint32_t phi, bool up, std::uint32_t block, std::uint32_t guard) const {
        const auto head = block_of_[phi];
        const auto& preds = f_.blocks[head].preds;
        std::vector<std::uint32_t> ways;
        std::ranges::copy_if(preds, std::back_inserter(ways), [&](std::uint32_t p) { return dominates(head, p); });
        auto limits = limits_of(phi, up, none, block, guard, ways);
        std::vector<Limit> behind;
        for (std::uint32_t k = 0; k < preds.size(); ++k) {
            const auto v = f_.extras[f_.insts[phi].extra + k];
            if (dominates(head, preds[k]) && behind.empty()) behind = limits_of(v, up, preds[k], head, guard);
        }
        for (const auto& limit : behind) {
            bool all = true;
            for (std::uint32_t k = 0; k < preds.size() && all; ++k) {
                const auto v = f_.extras[f_.insts[phi].extra + k];
                const auto& value = f_.insts[v];
                const auto& end = f_.insts[limit.value];
                const auto a = static_cast<std::int32_t>(value.imm), b = static_cast<std::int32_t>(end.imm);
                if (value.op == Op::Const && end.op == Op::Const && ((up ? a < b : a > b) || (limit.reached && a == b))) continue;
                const auto own = limits_of(v, up, preds[k], head, guard);
                all = std::ranges::find(own, limit) != own.end();
            }
            if (all && std::ranges::find(limits, limit) == limits.end()) limits.push_back(limit);
        }
        return limits;
    }

    std::string sum_bound(std::uint32_t id) const {
        const auto& access = f_.insts[id];
        const auto block = block_of_[id];
        const auto position = position_[id];
        const auto front = block_of_[access.guard];
        const auto at_guard = position_[access.guard];
        const auto& test = f_.insts[f_.insts[access.guard].operands[0]];
        if (test.op != Op::Lift || test.lifted.op != lift::Opcode::Less || !test.lifted.is_signed || test.lifted.width != 64) {
            return "is not below the length";
        }
        if (access.op != Op::Lift && access.op != Op::LoadElement && access.op != Op::StoreElement) return "has no subscript";
        auto index = access.op == Op::Lift ? id : access.operands[1];
        const auto& word = f_.insts[index];
        if (word.op == Op::Lift && word.lifted.op == lift::Opcode::Index) {
            if (word.lifted.width != 32 || (access.op != Op::Lift && access.aux != none)) return "has a subscript of another width";
            index = word.operands[0];
        } else if (access.op == Op::Lift) {
            return "makes no subscript";
        }
        Sum subscript;
        const auto whole = [&](std::uint32_t v) {
            return available(v, front, at_guard) || (f_.insts[v].op == Op::Phi && f_.blocks[block_of_[v]].preds.size() > 1 &&
                                                    dominates(front, block_of_[v]) && dominates(block_of_[v], block));
        };
        if (!add_to_sum(subscript, index, 1, 32, whole)) return "has a subscript that is no sum";
        // Terms of 32 bits times 2^20: this many stay far from 64 bits.
        if (subscript.terms.size() > 64) return "has a sum of too many terms";
        struct Variable {
            std::uint32_t first = none;
            std::int64_t factor = 0;
            bool up = false;
            std::vector<Limit> limits;
        };
        std::vector<Variable> variables;
        const auto end = [&](Sum& sum, std::uint32_t value, std::int64_t factor, std::int64_t beside) {
            sum.constant += factor * beside;
            if (f_.insts[value].op != Op::Const) {
                if (f_.insts[value].type != ValueType{Type::Int, 32} || !available(value, front, at_guard)) return false;
                sum.add(value, factor);
                return true;
            }
            return add_to_sum(sum, value, factor, 32, [](std::uint32_t) { return false; });
        };
        const auto beside = [](const Limit& limit, bool up) { return std::int64_t{limit.reached ? 0 : up ? -1 : 1}; };
        Sum around{{}, subscript.constant};
        for (const auto& [v, factor] : subscript.terms) {
            if (factor > (1 << 20) || factor < -(1 << 20)) return "has a factor too large";
            if (f_.insts[v].type != ValueType{Type::Int, 32}) return "has a subscript of another width";
            if (available(v, front, at_guard)) {
                around.add(v, factor);
                continue;
            }
            const auto head = block_of_[v];
            const auto name = "%" + std::to_string(v);
            auto first = none;
            std::int64_t step = 0;
            for (std::uint32_t k = 0; k < f_.blocks[head].preds.size(); ++k) {
                const auto value = f_.extras[f_.insts[v].extra + k];
                if (!dominates(head, f_.blocks[head].preds[k])) {
                    if (first != none) return "has " + name + " in a loop with two ways in";
                    first = value;
                    continue;
                }
                if (!steps_by(value, v, step)) return "has " + name + ", which does not count one way";
            }
            if (first == none || step == 0 || step > INT32_MAX || step < INT32_MIN) return "has " + name + ", which is no loop's variable";
            const bool up = step > 0;
            Variable variable{first, factor, up, limits_in(v, up, block, access.guard)};
            if (variable.limits.empty()) return "has " + name + ", which no test stops";
            std::erase_if(variable.limits, [&](const Limit& limit) {
                Sum last;
                return !end(last, limit.value, 1, beside(limit, up)) ||
                       ((limit.reached || (step != 1 && step != -1)) &&
                        !shown(last, up, (up ? INT32_MAX : INT32_MIN) - step, block, position));
            });
            if (variable.limits.empty()) return "has " + name + ", whose step may wrap";
            variables.push_back(std::move(variable));
        }
        Sum bound;
        if (!add_to_sum(bound, test.operands[0], 1, 64, [](std::uint32_t) { return false; })) return "may reach the length";
        const auto fits = [&](std::size_t choice) -> std::string {
            Sum least = around, most = around;
            for (const auto& one : variables) {
                const auto& limit = one.limits[choice % one.limits.size()];
                choice /= one.limits.size();
                const bool rising = one.up == (one.factor > 0);
                if (!end(rising ? least : most, one.first, one.factor, 0) ||
                    !end(rising ? most : least, limit.value, one.factor, beside(limit, one.up))) return "starts or ends at another value";
            }
            if (bound.terms != most.terms || most.constant > bound.constant) return "may reach the length";
            if (!shown(most, true, INT32_MAX, block, position)) return "may be too large for its 32 bits";
            if (!shown(least, false, 0, block, position)) return "may be below 0";
            return {};
        };
        // Any limit that holds will do, and the guards name one for each variable.
        std::size_t choices = 1;
        for (const auto& one : variables) choices = std::min<std::size_t>(choices * one.limits.size(), 1024);
        std::string wrong;
        for (std::size_t choice = 0; choice < choices; ++choice) {
            const auto why = fits(choice);
            if (why.empty()) return {};
            if (wrong.empty()) wrong = why;
        }
        return wrong;
    }

    // --- V16: an element access uses one state of its entry ------------------------------------
    //
    // The data pointer and the storage width of a LoadElement or StoreElement, and the length its
    // CheckIndex or Guard compares, are reads of one entry. On no path from one of these reads to
    // its use lies an op that may change what it read: the length detail::changes_lengths, the
    // data and the width also a Widen. V10 has the way on from the check to the access. An access
    // whose check the range pass removed names the length of its proof while passes still move
    // reads (forget_lengths). From there on it has no evidence for its bound. That rests on the
    // passes after dead code removal: they copy heads without effects and change branches, and
    // none carries a read across an op that may change a list. A pass that does has to keep the
    // names. A constant width is what a Guard compared the entry's width with.

    static bool moves_elements(const Inst& in) { return in.op == Op::Widen || detail::changes_lengths(in); }

    void entry_states() {
        std::vector<std::uint8_t> checked(f_.insts.size(), 0);
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (block_of_[id] == none || !reachable(block_of_[id])) continue;
            const bool element = in.op == Op::LoadElement || in.op == Op::StoreElement;
            if (!element && in.op != Op::Widen) continue;
            if (in.guard < f_.insts.size() && block_of_[in.guard] != none && !checked[in.guard]) {
                checked[in.guard] = 1;
                length_state(in.guard);
            }
            if (!element) continue;
            const auto entry = detail::element_entry(f_, in);
            if (entry == none) {
                fail("V16", at(id) + " has a data pointer that is not read from an entry");
                continue;
            }
            if (const auto change = change_between(in.operands[0], block_of_[id], position_[id], moves_elements); change != none) {
                fail("V16", at(id) + " uses the data pointer %" + std::to_string(in.operands[0]) + " read before %" +
                                std::to_string(change) + ", which may move the elements");
            }
            width_state(id, entry);
        }
    }

    // After range elimination an access can name the length itself. An
    // aggregate's check compares a count of elements derived from it.
    std::uint32_t checked_length(std::uint32_t check) const {
        const auto& in = f_.insts[check];
        if (in.op == Op::LoadLength) return check;
        auto length = none;
        if (in.op == Op::CheckIndex) length = in.operands[1];
        else if (in.op == Op::Guard && in.operands[0] < f_.insts.size()) length = f_.insts[in.operands[0]].operands[1];
        if (length >= f_.insts.size()) return none;
        if (f_.insts[length].op == Op::Lift && f_.insts[length].lifted.op == lift::Opcode::Divide) length = f_.insts[length].operands[0];
        return length < f_.insts.size() && f_.insts[length].op == Op::LoadLength ? length : none;
    }

    // The length that the CheckIndex or Guard `check` compares is still the entry's there.
    void length_state(std::uint32_t check) {
        const auto length = checked_length(check);
        if (length == none || length == check) return;
        const auto change = change_between(length, block_of_[check], position_[check], detail::changes_lengths, length);
        if (change != none) {
            fail("V16", at(check) + " compares with the length %" + std::to_string(length) + " read before %" +
                            std::to_string(change) + ", which may change it");
        }
    }

    // The width the access `id` uses is the storage width of `entry`, and still is there.
    void width_state(std::uint32_t id, std::uint32_t entry) {
        const auto width = f_.insts[id].operands[2];
        if (width >= f_.insts.size()) return; // V2 reports it.
        const auto& read = f_.insts[width];
        if (read.op == Op::LoadStorage) {
            if (read.operands[0] != entry) {
                fail("V16", at(id) + " uses the storage width %" + std::to_string(width) + " of another entry");
            } else if (const auto change = change_between(width, block_of_[id], position_[id], moves_elements); change != none) {
                fail("V16", at(id) + " uses the storage width %" + std::to_string(width) + " read before %" +
                                std::to_string(change) + ", which may change it");
            }
            return;
        }
        if (read.op != Op::Const) {
            fail("V16", at(id) + " has a storage width that is not read from an entry");
            return;
        }
        // Storage is no wider than eight bytes, and no narrower than declared.
        if (read.imm == 8 && f_.insts[id].imm == 8) return;
        for (std::uint32_t g = 0; g < f_.insts.size(); ++g) {
            const auto& guard = f_.insts[g];
            // A text or a byte string holds bytes.
            if (guard.op == Op::CheckKind && block_of_[g] != none && guard.operands[0] == entry && read.imm == 1 &&
                guard.imm < f_.type_tests.size() && available(g, block_of_[id], position_[id])) {
                const auto kind = static_cast<EntryKind>(f_.type_tests[guard.imm].kind);
                if (kind == EntryKind::Text || kind == EntryKind::Bytes) return;
            }
            if (guard.op != Op::Guard || block_of_[g] == none || guard.operands[0] >= f_.insts.size()) continue;
            const auto& compare = f_.insts[guard.operands[0]];
            if (compare.op != Op::Lift || compare.lifted.op != lift::Opcode::Equal) continue;
            const auto& storage = f_.insts[compare.operands[0]];
            const auto& value = f_.insts[compare.operands[1]];
            if (storage.op != Op::LoadStorage || storage.operands[0] != entry || value.op != Op::Const || value.imm != read.imm) continue;
            if (available(g, block_of_[id], position_[id]) &&
                change_between(compare.operands[0], block_of_[id], position_[id], moves_elements) == none) return;
        }
        fail("V16", at(id) + " has a constant storage width that no guard shows to be its entry's");
    }

    // What is wrong with the order that the NotEqual `in` claims through its guard, or nothing.
    // The range analysis reads the true edge of `i != n` as i < n (i > n counting down), which
    // holds while i steps by one towards n from a start that the guard puts at or before n. So
    // the operand the comparison marks has to be the phi of a loop head whose every back edge
    // gives it the step, or, where the passes took the back edges away, the start itself; and
    // the guard has to compare that start with the other operand, in the same order.
    std::string not_equal_order(const Inst& in) const {
        const auto known = [&](std::uint32_t v) { return v < f_.insts.size(); };
        const auto variable = in.operands[in.imm & 1U];
        const auto bound = in.operands[1 - (in.imm & 1U)];
        if (in.imm > 7 || !known(variable) || !known(bound)) return "does not say which operand its guard starts";
        const bool down = (in.imm & 2U) != 0;
        std::vector<std::uint32_t> starts{variable};
        std::uint32_t head = none;
        if (f_.insts[variable].op == Op::Phi && block_of_[variable] != none) {
            const auto h = block_of_[variable];
            const auto& phi = f_.insts[variable];
            const auto& preds = f_.blocks[h].preds;
            std::vector<std::uint32_t> entering;
            for (std::uint32_t k = 0; k < preds.size() && k < phi.count; ++k) {
                const auto v = f_.extras[phi.extra + k];
                if (!reachable(preds[k]) || !dominates(h, preds[k])) {
                    entering.push_back(v);
                    continue;
                }
                head = h;
                if (!known(v) || !steps_by_one(f_.insts[v], variable, down)) {
                    return "marks %" + std::to_string(variable) + ", which does not count by one towards the bound";
                }
            }
            if (head != none) starts = std::move(entering);
        }
        // A guard whose comparison folded to a constant no longer says what it compared.
        const auto condition = f_.insts[in.guard].operands[0];
        if (!known(condition) || f_.insts[condition].op != Op::Lift) return {};
        const auto& compare = f_.insts[condition];
        if (compare.lifted.op != (down ? lift::Opcode::GreaterEqual : lift::Opcode::LessEqual) ||
            compare.lifted.is_signed != ((in.imm & 4U) != 0)) {
            return "names a guard of another order";
        }
        if (std::find(starts.begin(), starts.end(), compare.operands[0]) == starts.end()) {
            return "marks %" + std::to_string(variable) + ", which its guard does not start";
        }
        // The other operand: the guard's bound, a copy of it (a constant is made again in the
        // preheader), or a phi of the same head that carries it.
        const auto limit = compare.operands[1];
        const auto same = [&](std::uint32_t v) {
            return v == limit || (known(v) && known(limit) && f_.insts[v].op == Op::Const && f_.insts[limit].op == Op::Const &&
                                  f_.insts[v].imm == f_.insts[limit].imm);
        };
        if (same(bound)) return {};
        const auto& other = f_.insts[bound];
        if (head != none && other.op == Op::Phi && block_of_[bound] == head) {
            for (std::uint32_t k = 0; k < other.count; ++k) {
                if (same(f_.extras[other.extra + k])) return {};
            }
        }
        return "compares with %" + std::to_string(bound) + ", which its guard does not bound";
    }

    // Whether `in` is `v` plus one, or minus one when `down`.
    bool steps_by_one(const Inst& in, std::uint32_t v, bool down) const {
        if (in.op != Op::Lift) return false;
        const auto one = [&](std::uint32_t id) {
            return id < f_.insts.size() && f_.insts[id].op == Op::Const && f_.insts[id].imm == 1;
        };
        const auto op = in.lifted.op;
        if (down) {
            return (op == lift::Opcode::Subtract || op == lift::Opcode::SubtractWrapping) && in.operands[0] == v && one(in.operands[1]);
        }
        return (op == lift::Opcode::Add || op == lift::Opcode::AddWrapping) &&
               ((in.operands[0] == v && one(in.operands[1])) || (in.operands[1] == v && one(in.operands[0])));
    }

    // The loop preheader can read one list's length across appends to
    // another. Check the proof independently of the motion pass. Only
    // objects have storage aliases. The guard must compare the exact
    // handles used by both lookups and the append's helper. Both the
    // length read and the guard must dominate the append. Their order
    // can vary: value numbering can reuse a length from before the loop.
    // Both see the same SSA handle at the append, since re-entering its
    // definition would also pass the read and the guard again.
    bool separate_append(std::uint32_t length, std::uint32_t id) const {
        const auto& append = f_.insts[id];
        if (append.op != Op::Append || !append.count || append.extra >= f_.extras.size()) return false;
        const auto block = block_of_[length];
        if (block == none || !available(length, block_of_[id], position_[id])) return false;
        const auto handle = [&](std::uint32_t entry) {
            if (entry >= f_.insts.size()) return none;
            const auto& lookup = f_.insts[entry];
            const auto h = lookup.operands[0];
            if (lookup.op != Op::Lookup || lookup.imm || h >= f_.insts.size() || f_.insts[h].type.type != Type::Ref)
                return none;
            return h;
        };
        const auto entry = f_.insts[length].operands[0];
        const auto source = handle(entry);
        const auto destination = handle(append.operands[1]);
        if (source == none || destination == none || source == destination || destination != f_.extras[append.extra])
            return false;
        bool list = false, distinct = false;
        // The list kind may already have been checked by the iterator
        // setup in a predecessor of the preheader.
        for (std::uint32_t g = 0; g < f_.insts.size(); ++g) {
            const auto& guard = f_.insts[g];
            if (block_of_[g] == none) continue;
            if (guard.op == Op::CheckKind && guard.operands[0] == entry && guard.imm < f_.type_tests.size() &&
                static_cast<EntryKind>(f_.type_tests[guard.imm].kind) == EntryKind::List &&
                available(g, block, position_[length])) list = true;
            if (guard.op != Op::Guard || !f_.blocks[block_of_[g]].preheader || guard.operands[0] >= f_.insts.size() ||
                !available(g, block_of_[id], position_[id])) continue;
            const auto& test = f_.insts[guard.operands[0]];
            if (test.op != Op::Lift || test.lifted.op != lift::Opcode::NotEqual || test.lifted.width != 64) continue;
            const auto a = test.operands[0], b = test.operands[1];
            if ((a == source && b == destination) || (a == destination && b == source)) distinct = true;
        }
        return list && distinct;
    }

    // The first op that `changes` selects on some path from `from` to the
    // place `to` in block `to_block` (which `from` dominates), or none.
    // A path that returns to `from`'s block passes `from` again, so within
    // one block only the ops between the two count.
    template <typename Changes>
    std::uint32_t change_between(std::uint32_t from, std::uint32_t to_block, std::size_t to, Changes changes,
                                 std::uint32_t length = none) const {
        const auto from_block = block_of_[from];
        const auto scan = [&](std::uint32_t b, std::size_t begin, std::size_t end) -> std::uint32_t {
            const auto& insts = f_.blocks[b].insts;
            for (auto k = begin; k < end && k < insts.size(); ++k) {
                if (changes(f_.insts[insts[k]]) && (length == none || !separate_append(length, insts[k]))) return insts[k];
            }
            return none;
        };
        if (from_block == to_block) return scan(to_block, position_[from] + 1, to);
        if (const auto hit = scan(to_block, 0, to); hit != none) return hit;
        std::vector<std::uint8_t> seen(f_.blocks.size(), 0);
        // A copy, not the iterator-range constructor: GCC 14 inlines that one
        // into a false -Wfree-nonheap-object warning here.
        std::vector<std::uint32_t> work = f_.blocks[to_block].preds;
        while (!work.empty()) {
            const auto b = work.back();
            work.pop_back();
            if (b >= seen.size() || seen[b] || !reachable(b)) continue;
            seen[b] = 1;
            if (b == from_block) {
                if (const auto hit = scan(b, position_[from] + 1, f_.blocks[b].insts.size()); hit != none) return hit;
                continue;
            }
            if (const auto hit = scan(b, 0, f_.blocks[b].insts.size()); hit != none) return hit;
            work.insert(work.end(), f_.blocks[b].preds.begin(), f_.blocks[b].preds.end());
        }
        return none;
    }

    // An append writes what its exit appends: one word of the width the list
    // declares, or every word of an aggregate element at eight bytes each. A
    // list that can hold references names the write as one.
    void append(std::uint32_t id, const Inst& in) {
        const auto& exit = *f_.exits[in.aux];
        if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::AppendElement || exit.arguments.empty() ||
            exit.arguments[0].type >= image_.types.size() ||
            image_.types[exit.arguments[0].type].kind != nvr::TypeKind::List) {
            return fail("V2", at(id) + " is an append whose exit appends to no list");
        }
        const auto list = exit.arguments[0].type;
        const auto* components = nvr::collection_components(image_, list);
        if (in.operands[2] != none) {
            if (components != nullptr) fail("V2", at(id) + " appends one word to a list of aggregates");
        } else if (components == nullptr || components->empty() || components->size() > max_append_words) {
            fail("V2", at(id) + " appends words to a list without such aggregates");
        } else {
            if (in.count != 1 + components->size()) fail("V2", at(id) + " does not append every word of its element");
            if (in.imm != 8) fail("V2", at(id) + " appends the words of an aggregate at another width than eight bytes");
        }
        if (appends_reference(image_, list) && (in.flags & RefWrite) == 0) {
            fail("V2", at(id) + " appends a reference without a barrier");
        }
    }

    void removal(std::uint32_t id, const Inst& in) {
        const auto& exit = *f_.exits[in.aux];
        if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::RemoveElement ||
            exit.arguments.size() != 2 || exit.arguments[0].type >= image_.types.size() ||
            image_.types[exit.arguments[0].type].kind != nvr::TypeKind::List) {
            return fail("V2", at(id) + " is a removal whose exit removes from no list");
        }
        const auto list = exit.arguments[0].type;
        const auto* components = nvr::collection_components(image_, list);
        if (in.count != 2) fail("V2", at(id) + " does not take a list and an index");
        if (removed_words(in.imm) != (components != nullptr ? components->size() : 1)) {
            fail("V2", at(id) + " removes another number of words than its element has");
        }
        if (appends_reference(image_, list)) {
            if ((in.flags & RefWrite) == 0) fail("V2", at(id) + " removes a reference without a barrier");
            if (!inline_overwrites(f_.variant)) {
                fail("V2", at(id) + " removes a reference that the variant's helper has to record");
            }
        }
    }

    // --- V11: storage regions (NVR 1.7) ------------------------------------------------------
    //
    // A storage region operation runs as a Helper of the program's own frame, through the
    // reference state that keeps the task's regions: never as a state call or a fast path, and
    // never inside an inlined callee, whose frame a region would outlive. A program that enters
    // one is marked, and also marked as returning with one open unless its blocks show that no
    // return does: native code pops the frame of an unmarked one in place, which releases nothing.

    void regions() {
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (block_of_[id] == none || !reachable(block_of_[id])) continue;
            if (in.op != Op::Helper && in.op != Op::StateCall && in.op != Op::AllocObject && in.op != Op::Append &&
                in.op != Op::FastOp) continue;
            if (in.aux >= f_.exits.size()) continue;
            const auto& exit = *f_.exits[in.aux];
            if (exit.kind != nvr::ExitKind::State || !nvr::is_region_operation(exit.operation)) continue;
            if (in.op != Op::Helper) {
                fail("V11", at(id) + " runs a storage region operation other than as a helper");
            } else if (in.state != none && in.state < f_.states.size() && f_.states[in.state].caller != none) {
                fail("V11", at(id) + " runs a storage region operation inside an inlined callee");
            }
            if (exit.operation == nvr::StateOp::EnterRegion && !f_.enters_region) {
                fail("V11", at(id) + " enters a storage region in a program not marked as entering one");
            }
        }
        if (!f_.returns_open && f_.function < image_.functions.size()) {
            const auto problem = open_at_return(image_.functions[f_.function]);
            if (!problem.empty()) fail("V11", "a program marked as returning with nothing open " + problem);
        }
    }

    // Why a return of `function` might find a region, a class hook event or a task scope of its
    // frame open; empty when none can. It follows every path from the first block with the slots
    // that hold the open regions' tokens, each path to a block with the slots it had there, and
    // gives up on what it cannot follow. tier2::returns_in_region decides the mark; this shares
    // nothing with it.
    std::string open_at_return(const nvr::Function& function) const {
        struct Path {
            std::uint32_t block;
            std::vector<std::uint32_t> tokens;
            auto operator<=>(const Path&) const = default;
        };
        if (function.blocks.empty()) return {}; // Nothing in it returns; a valid image has none.
        std::set<Path> seen;
        std::vector<Path> paths{{0, {}}};
        while (!paths.empty()) {
            auto path = std::move(paths.back());
            paths.pop_back();
            if (path.block >= function.blocks.size()) return "names a block it does not have";
            if (!seen.insert(path).second) continue;
            const auto here = "at image block " + std::to_string(path.block);
            if (seen.size() > 4 * function.blocks.size() + 16) return "has too many states of its regions " + here;
            for (const auto& exit : function.blocks[path.block].exits) {
                auto tokens = path.tokens;
                std::set<std::uint32_t> written;
                for (const auto& assignment : exit.assignments) written.insert(assignment.slot);
                std::vector<std::uint32_t> next{exit.resume};
                switch (exit.kind) {
                case nvr::ExitKind::Trap:
                case nvr::ExitKind::MessageTrap: continue;
                case nvr::ExitKind::Return:
                    if (!tokens.empty()) return "returns with a region open " + here;
                    continue;
                case nvr::ExitKind::Continue: break;
                case nvr::ExitKind::Call: {
                    if (exit.target >= image_.functions.size()) return "calls no function " + here;
                    const auto words = 1 + image_.functions[exit.target].more_results.size();
                    for (std::uint32_t word = 0; exit.result_slot != nvr::absent && word < words; ++word) {
                        written.insert(exit.result_slot + word);
                    }
                    break;
                }
                case nvr::ExitKind::Host:
                    written.insert({exit.result_slot, exit.error_slot});
                    next.push_back(exit.error_resume);
                    break;
                case nvr::ExitKind::Scheduler:
                    if (exit.scheduler == nvr::SchedulerOp::ScopeEnter && task_variant(f_.variant)) {
                        return "enters a task scope " + here;
                    }
                    written.insert(exit.result_slot);
                    break;
                case nvr::ExitKind::State:
                    if (exit.operation == nvr::StateOp::HookEnter) return "opens a class hook event " + here;
                    if (exit.operation == nvr::StateOp::ReleaseRegion) {
                        // With none of the frame's open there is only the trap.
                        if (tokens.empty()) continue;
                        if (exit.arguments.empty() || exit.arguments[0].kind != nvr::ValueKind::Slot) {
                            return "releases an unknown region " + here;
                        }
                        while (!tokens.empty() && tokens.back() != exit.arguments[0].index) tokens.pop_back();
                        if (tokens.empty()) return "releases an unknown region " + here;
                        tokens.pop_back();
                    }
                    written.insert(exit.result_slot);
                    break;
                }
                for (const auto token : tokens) {
                    if (written.contains(token)) return "writes the slot of an open region's token " + here;
                }
                if (exit.kind == nvr::ExitKind::State && exit.operation == nvr::StateOp::EnterRegion) {
                    if (exit.result_slot == nvr::absent) return "drops a region's token " + here;
                    tokens.push_back(exit.result_slot);
                }
                for (const auto block : next) paths.push_back({block, tokens});
            }
        }
        return {};
    }

    // --- V12: heap reads and writes go through a checked entry ---------------------------------
    //
    // A read or write of an entry's words at a fixed offset (a field, the initialized bit, the
    // tag, the length, the data pointer, the storage width, a list's version) names a Lookup that
    // deoptimizes for nil, and a CheckKind on that entry dominates it whose test admits only
    // entries that have those words: objects whose every accepted layout has the field (and, for
    // a field access with a constant offset, the initialized-word count the offset assumes), a
    // collection for the length, data and storage, a list for the version.

    bool kind_admits(Op op, const TypeTest& test, std::uint64_t field, std::uint32_t words) const {
        const auto kind = static_cast<EntryKind>(test.kind);
        switch (op) {
        case Op::LoadField:
        case Op::StoreField:
        case Op::CheckInit:
            if (kind != EntryKind::Object) return false;
            for (const auto layout : test.types) {
                if (layout >= image_.layouts.size()) return false;
                const auto count = image_.layouts[layout].fields.size();
                if (field >= count) return false;
                if (words != none && op != Op::CheckInit && (count + 63) / 64 != words) return false;
            }
            return true;
        case Op::LoadLength:
        case Op::LoadData:
        case Op::LoadStorage:
            return test.kind <= static_cast<std::uint8_t>(EntryKind::Bytes) && kind != EntryKind::Object;
        case Op::TextRun:
            // `field` is which of its two entries.
            return field == 0 ? kind == EntryKind::List : kind == EntryKind::Text || kind == EntryKind::Bytes;
        case Op::LoadVersion: return kind == EntryKind::List;
        case Op::TextEqual:
        case Op::TextKernel:
        case Op::PureKernel: return kind == EntryKind::Text;
        default: return true;
        }
    }

    void entries() {
        // The CheckKinds of each entry, as a list through `next_kind`.
        std::vector<std::uint32_t> first_kind(f_.insts.size(), none);
        std::vector<std::uint32_t> next_kind(f_.insts.size(), none);
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (in.op == Op::CheckKind && in.operands[0] != none && in.operands[0] < f_.insts.size() &&
                block_of_[id] != none) {
                next_kind[id] = first_kind[in.operands[0]];
                first_kind[in.operands[0]] = id;
            }
        }
        const auto check_entry = [&](std::uint32_t id, const Inst& in, std::uint32_t entry, std::uint64_t field) {
            if (entry == none || entry >= f_.insts.size() || f_.insts[entry].op != Op::Lookup ||
                (f_.insts[entry].imm & 1U) != 0) {
                fail("V12", at(id) + " reads an entry that is not a lookup that deoptimizes for nil");
                return;
            }
            if (in.op == Op::LoadTag) return;
            const auto words = in.op == Op::CheckInit ? none : in.aux;
            bool checked = false;
            for (auto k = first_kind[entry]; !checked && k != none; k = next_kind[k]) {
                const auto& test_id = f_.insts[k].imm;
                checked = test_id < f_.type_tests.size() && available(k, block_of_[id], position_[id]) &&
                          kind_admits(in.op, f_.type_tests[test_id], field, words);
            }
            if (!checked) {
                fail("V12", at(id) + " has no dominating kind check of entry %" + std::to_string(entry) +
                                " that admits only entries with the words it accesses");
            }
        };
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (block_of_[id] == none || !reachable(block_of_[id])) continue;
            if (in.op == Op::TextEqual) {
                check_entry(id, in, in.operands[0], in.imm);
                check_entry(id, in, in.operands[1], in.imm);
                continue;
            }
            if (in.op == Op::TextKernel) {
                check_entry(id, in, in.operands[1], in.imm);
                continue;
            }
            if (in.op == Op::PureKernel) {
                if (!pure_kernel_shape(in)) continue;  // V17
                each_kernel_text(in, [&](std::uint32_t entry, std::uint32_t) { check_entry(id, in, entry, 0); });
                continue;
            }
            if (in.op == Op::TextRun) {
                for (std::uint32_t j = 0; j < in.count; ++j) {
                    const auto entry = f_.extras[in.extra + j];
                    // A text constant itself is no entry (V2 has its rule).
                    if (j == 1 && entry != none && f_.insts[entry].op == Op::RunConst) continue;
                    check_entry(id, in, entry, j);
                }
                continue;
            }
            switch (in.op) {
            case Op::LoadField:
            case Op::StoreField:
            case Op::CheckInit:
            case Op::LoadLength:
            case Op::LoadData:
            case Op::LoadStorage:
            case Op::LoadVersion:
            case Op::LoadTag: break;
            default: continue;
            }
            check_entry(id, in, in.operands[0], in.imm);
        }
    }

    // --- V17: a direct kernel call is one the kernel table allows, charged as it says ----------
    //
    // The kernel is one that detail::pure_kernel admits, so it neither allocates, waits nor sees
    // anything but its operands, which are as many as it takes. A text's length is the LoadLength of
    // the same entry: the kernel reads as far as it says. C and K at the call are those of its state,
    // but for the charge: K has the kernel's formula of the operands added. Passes rewrite that
    // arithmetic, so what is compared is not its shape but what it gives, for the lengths and scalars
    // at which the formulas of the table bend (0, the multiples of their divisors and the values beside
    // them, equal and unequal ones, negative ones) and for others, with every value the arithmetic
    // starts from set to the same bits on both sides. That is a test, not a proof, of the charge.

    bool pure_kernel_shape(const Inst& in) const {
        return in.imm < kernels::kKernelCount && detail::pure_kernel(kernels::kKernels[in.imm]) &&
               in.count == detail::pure_kernel_operands(kernels::kKernels[in.imm]);
    }

    // Calls `visit` with the entry and the length of each text the kernel takes.
    template <typename Visit>
    void each_kernel_text(const Inst& in, Visit&& visit) const {
        const auto& info = kernels::kKernels[in.imm];
        auto next = in.extra;
        for (std::size_t p = 0; p < detail::pure_kernel_arguments(info); ++p) {
            if (info.params[p] == kernels::Kind::Text) {
                visit(f_.extras[next], f_.extras[next + 1]);
                next += 2;
            } else {
                ++next;
            }
        }
    }

    // What arithmetic gives when each value it starts from has the bits `leaf` gives it.
    template <typename Leaf>
    std::uint64_t sample(std::uint32_t v, std::map<std::uint32_t, std::uint64_t>& known, const Leaf& leaf) const {
        if (v == none || v >= f_.insts.size()) return 0;
        if (const auto found = known.find(v); found != known.end()) return found->second;
        const auto& in = f_.insts[v];
        std::uint64_t bits = 0;
        const auto operand = [&](int k) { return sample(in.operands[k], known, leaf); };
        if (in.op == Op::Const) {
            bits = in.imm;
        } else if (in.op == Op::CounterAdd) {
            bits = operand(0) + in.imm;
        } else if (in.op == Op::Select && in.count != 0) {
            const auto chosen = operand(0);
            bits = chosen < in.count ? sample(f_.extras[in.extra + chosen], known, leaf) : 0;
        } else if (in.op == Op::Lift && (in.flags & Checked) == 0 && !lift::float_opcode(in.lifted.op)) {
            const auto a = operand(0);
            const auto b = in.operands[1] == none ? 0 : operand(1);
            bool failed = false;
            const auto value = lift::evaluate(in.lifted, a, b, failed);
            bits = failed ? 0 : value;
        } else {
            bits = leaf(v);
        }
        known.emplace(v, bits);
        return bits;
    }

    // A kernel tried before its helper names its exit's kernel and types, and
    // its counters are those of its frame state, which is no inlined callee's:
    // native code hands them over from there.
    void text_kernel(std::uint32_t id, const Inst& in) {
        if (!charges_steps(in.imm)) return;
        const auto* exit = in.aux < f_.exits.size() ? f_.exits[in.aux] : nullptr;
        if (exit == nullptr || in.count != exit->arguments.size() || detail::text_kernel_spec(image_, *exit) != in.imm) {
            fail("V17", at(id) + " tries a kernel, or passes operands, that its exit does not allow");
        }
        if (in.state == none || in.state >= f_.states.size()) return;  // V3
        if (f_.states[in.state].caller != none) fail("V17", at(id) + " tries a kernel in an inlined callee");
        if (f_.states[in.state].blocks != in.operands[0]) fail("V17", at(id) + " counts other blocks than its frame state");
    }

    void pure_kernels() {
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (in.op == Op::FastOp && block_of_[id] != none && reachable(block_of_[id])) text_kernel(id, in);
            if (in.op != Op::PureKernel || block_of_[id] == none || !reachable(block_of_[id])) continue;
            if (!pure_kernel_shape(in)) {
                fail("V17", at(id) + " calls a kernel, or passes operands, that the table does not allow");
                continue;
            }
            each_kernel_text(in, [&](std::uint32_t entry, std::uint32_t length) {
                if (length == none || f_.insts[length].op != Op::LoadLength || f_.insts[length].operands[0] != entry) {
                    fail("V17", at(id) + " passes a length that is not the one of its text");
                }
            });
            if (in.state == none || in.state >= f_.states.size()) continue;  // V3
            const auto& state = f_.states[in.state];
            if (state.kernel_steps == none || state.blocks == none || in.operands[0] == none || in.operands[2] == none) {
                fail("V17", at(id) + " has no kernel steps to add its charge to");
                continue;
            }
            const auto& info = kernels::kKernels[in.imm];
            static constexpr std::uint64_t bends[] = {0, 1, 15, 16, 17, 31, 32, 33, 47, 48, 63, 64, 65, 127, 128, 129, 1000, 4096};
            std::uint64_t random = 0x9E3779B97F4A7C15ULL;
            const auto next_random = [&] {
                random ^= random << 13;
                random ^= random >> 7;
                random ^= random << 17;
                return random;
            };
            for (std::uint32_t round = 0; round < 256; ++round) {
                // A leaf's bits: a length is one, any other value of its width.
                const auto leaf = [&](std::uint32_t v) -> std::uint64_t {
                    const auto r = next_random();
                    const bool length = f_.insts[v].op == Op::LoadLength;
                    const auto width = f_.insts[v].type.type == Type::Int ? f_.insts[v].type.width : 64;
                    auto bits = (r & 7U) != 0 ? bends[(r >> 3) % std::size(bends)] : r >> 17;
                    if (length) return bits;
                    if ((r & 0x700U) == 0) bits = r >> 1;
                    if ((r & 0x1800U) == 0) bits = ~bits;
                    return width >= 64 ? bits : bits & ((std::uint64_t{1} << width) - 1);
                };
                std::map<std::uint32_t, std::uint64_t> known;
                const auto value = [&](std::uint32_t v) { return sample(v, known, leaf); };
                std::vector<std::uint64_t> seen;
                auto next = in.extra;
                for (std::size_t p = 0; p < detail::pure_kernel_arguments(info); ++p) {
                    if (info.params[p] == kernels::Kind::Text) {
                        seen.push_back(value(f_.extras[next + 1]));
                        next += 2;
                    } else {
                        seen.push_back(nvm::detail::formula_scalar(info.params[p], value(f_.extras[next++])));
                    }
                }
                seen.resize(info.param_count);  // the places of the results
                if (value(in.operands[2]) - value(state.kernel_steps) != info.cost.compute(seen.data())) {
                    fail("V17", at(id) + " does not charge what " + info.name + " costs");
                    break;
                }
                if (value(in.operands[0]) != value(state.blocks)) {
                    fail("V17", at(id) + " counts other blocks than its frame state");
                    break;
                }
            }
        }
    }

    // --- V15: a TextRun leaves the frame at a later arrival at its block -----------------------
    //
    // A TextRun appends bytes and charges steps, and the checks of its image block still come after
    // it. They are sound because the turns are whole turns of the loop at whose head it stands: the
    // frame after them is the one at another arrival there. So it stands in the block that starts
    // the image block, its RunCounter follows at once, and every state of the same execution of the
    // image block after it holds that count, which only the head's state after the turns does.

    void text_runs() {
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            if (!reachable(b)) continue;
            const auto& insts = f_.blocks[b].insts;
            std::uint32_t count = none;
            for (std::size_t k = 0; k < insts.size(); ++k) {
                const auto& in = f_.insts[insts[k]];
                if (in.op == Op::RunCounter && (k == 0 || insts[k - 1] != in.operands[1])) {
                    fail("V15", at(insts[k]) + " does not follow its run at once");
                }
                if (in.op == Op::RunByte && (in.operands[0] == none || block_of_[in.operands[0]] != b)) {
                    fail("V15", at(insts[k]) + " is not in the block of its run");
                }
                if (in.op != Op::TextRun) {
                    if (count != none && !later_arrival(in, b, count)) {
                        fail("V15", at(insts[k]) + " has a frame state from before the turns of a run");
                    }
                    continue;
                }
                if (!f_.blocks[b].image_start || count != none) fail("V15", at(insts[k]) + " is not at a loop's head");
                if (k + 1 >= insts.size() || f_.insts[insts[k + 1]].op != Op::RunCounter ||
                    f_.insts[insts[k + 1]].operands[1] != insts[k]) {
                    fail("V15", at(insts[k]) + " has no count");
                    break;
                }
                count = insts[k + 1];
            }
            if (count == none) continue;
            // The rest of the image block's execution.
            std::vector<std::uint8_t> seen(f_.blocks.size(), 0);
            std::vector<std::uint32_t> work{b};
            while (!work.empty()) {
                const auto x = work.back();
                work.pop_back();
                for (const auto s : f_.blocks[x].succs) {
                    const auto& next = f_.blocks[s];
                    if (seen[s] || next.image_start || next.origin_block != f_.blocks[b].origin_block ||
                        next.origin_function != f_.blocks[b].origin_function) {
                        continue;
                    }
                    seen[s] = 1;
                    work.push_back(s);
                    for (const auto id : next.insts) {
                        if (!later_arrival(f_.insts[id], b, count)) {
                            fail("V15", at(id) + " has a frame state from before the turns of a run");
                        }
                    }
                }
            }
        }
    }

    // Whether the frame state of `in`, if it is one to run the image block of
    // `b` again from, is of the arrival with the count `count`. A state with
    // another caller than the head's is of another inlined call of the same
    // function, which has arrivals of its own: its count is made from `count`.
    bool later_arrival(const Inst& in, std::uint32_t b, std::uint32_t count) const {
        if (in.state == none || in.state >= f_.states.size() || (in.flags & Checked) == 0) return true;
        const auto& state = f_.states[in.state];
        if (state.function != f_.blocks[b].origin_function || state.block != f_.blocks[b].origin_block) return true;
        if (state.blocks == count) return true;
        for (const auto id : f_.blocks[b].insts) {
            const auto at_head = f_.insts[id].state;
            if (at_head == none || at_head >= f_.states.size()) continue;
            const auto& head = f_.states[at_head];
            if (head.function != state.function || head.block != state.block) continue;
            return !same_caller(head, state) && counts_on(state.blocks, count);
        }
        return false;
    }

    // Whether the counter `value` is `from` or `from` and what was added to it.
    bool counts_on(std::uint32_t value, std::uint32_t from) const {
        for (std::size_t steps = 0; steps < f_.insts.size() && value < f_.insts.size(); ++steps) {
            if (value == from) return true;
            if (f_.insts[value].op != Op::CounterAdd) return false;
            value = f_.insts[value].operands[0];
        }
        return false;
    }

    // Whether two frame states of a function are of the same inlined call.
    bool same_caller(const FrameState& a, const FrameState& b) const {
        auto x = a.caller, y = b.caller;
        while (x != none && y != none && x < f_.states.size() && y < f_.states.size() && x != y) {
            const auto& left = f_.states[x];
            const auto& right = f_.states[y];
            if (left.function != right.function || left.block != right.block) return false;
            x = left.caller;
            y = right.caller;
        }
        return x == y;
    }

    const nvr::Image& image_;
    const Function& f_;
    std::vector<std::string> violations_;
    std::vector<std::uint32_t> block_of_;
    std::vector<std::uint32_t> position_;
    // The virtual root and the blocks it reaches, in reverse postorder.
    std::vector<std::uint32_t> order_;
    std::vector<std::uint32_t> number_;
    std::vector<std::uint32_t> preorder_;
    std::vector<std::uint32_t> subtree_;
    // Rows of `frame_width_` words, a bit for each slot and then each flag of
    // the physical frame: by op, through `written_row_`, and by frame state
    // (two rows each), through `frame_row_`.
    std::size_t frame_width_ = 0;
    std::vector<std::uint64_t> written_before_;
    std::vector<std::uint32_t> written_row_;
    std::vector<std::uint64_t> frame_words_;
    std::vector<std::uint32_t> frame_row_;
    std::map<std::uint32_t, detail::FrameLiveness> frame_liveness_;
    FrameReads frame_reads_{image_};
    mutable std::vector<std::optional<std::vector<std::uint32_t>>> state_values_;
    std::uint32_t root_ = 0;
};

} // namespace

std::vector<std::string> verify(const nvr::Image& image, const Function& function) {
    return Verifier(image, function).run();
}

bool detail::guards_hold(const nvr::Image& image, const Function& function) {
    return Verifier(image, function).guards_hold();
}

std::string describe(const Function& f) {
    std::ostringstream out;
    out << "function " << f.function << ": " << f.insts.size() << " values, " << f.blocks.size() << " blocks, "
        << f.states.size() << " states\n";
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        const auto& block = f.blocks[b];
        out << "b" << b;
        if (block.entry != none) out << " (entry " << block.entry << ")";
        if (block.preheader) out << " (preheader)";
        if (block.origin_block != none) out << " [image block " << block.origin_block << (block.image_start ? ", start" : "") << "]";
        out << " preds";
        for (const auto p : block.preds) out << " b" << p;
        out << "\n";
        for (const auto id : block.insts) {
            const auto& in = f.insts[id];
            out << "  %" << id << " = " << name_of(in.op) << " " << type_name(in.type);
            for (const auto operand : in.operands) {
                if (operand != none) out << " %" << operand;
            }
            if (in.count != 0) {
                out << " [";
                for (std::uint32_t i = 0; i < in.count; ++i) out << (i ? " " : "") << f.extras[in.extra + i];
                out << "]";
            }
            if (in.op == Op::Const || in.op == Op::Mask || in.op == Op::CounterAdd || in.op == Op::Budget ||
                in.op == Op::EntryLoad || in.op == Op::EntryFlag || in.op == Op::Leave || in.op == Op::Call ||
                in.op == Op::SwitchCheck || static_cast<int>(in.op) >= static_cast<int>(Op::CheckNotNil)) {
                out << " #" << in.imm;
            }
            if ((in.op == Op::LoadField || in.op == Op::StoreField) && in.aux != none) out << " words " << in.aux;
            if (in.op == Op::Lift) out << " op" << static_cast<int>(in.lifted.op);
            if ((in.flags & Deferred) != 0) out << " deferred";
            if ((in.flags & Unsettled) != 0) out << " unsettled";
            if (in.op == Op::Canon && in.aux != none) out << " settles %" << in.aux;
            if ((in.flags & BoundsProven) != 0) out << " bounds proved";
            if (in.state != none) out << " state " << in.state;
            if (in.guard != none) out << " guard %" << in.guard;
            if (in.op == Op::Jump || in.op == Op::Branch || in.op == Op::Switch || in.op == Op::Dispatch) {
                out << " ->";
                for (const auto s : block.succs) out << " b" << s;
            }
            out << "\n";
        }
    }
    for (std::uint32_t s = 0; s < f.states.size(); ++s) {
        const auto& state = f.states[s];
        out << "state " << s << ": function " << state.function << " block " << state.block << " C %" << state.blocks;
        if (state.caller != none) out << " caller " << state.caller;
        out << "\n ";
        for (std::uint32_t r = 0; r < state.slots.size(); ++r) {
            const auto& slot = state.slots[r];
            if (slot.kind == StateSlot::Kind::Unchanged && state.flags[r].kind == StateFlag::Kind::Unchanged) continue;
            out << " s" << r << "=";
            out << (slot.kind == StateSlot::Kind::Value ? "%" + std::to_string(slot.value)
                    : slot.kind == StateSlot::Kind::Const ? "#" + std::to_string(slot.value)
                    : slot.kind == StateSlot::Kind::Dead  ? std::string("dead") : std::string("."));
            out << (state.flags[r].kind == StateFlag::Kind::One ? "!" : state.flags[r].kind == StateFlag::Kind::Value
                                                                         ? "?%" + std::to_string(state.flags[r].value)
                                                                         : std::string());
        }
        out << "\n";
    }
    return out.str();
}

} // namespace neura::nvm::tier3
