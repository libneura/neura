#include "tier3.hpp"
#include "heap.hpp"
#include "tier3_frame_liveness.hpp"

#include "tier3_bounds.hpp"
#include "lift/evaluate.hpp"
#include "tier3_passes.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <sstream>

namespace neura::nvm::tier3 {
namespace {

bool has_value(Op op) {
    switch (op) {
    case Op::Const:
    case Op::RunConst:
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
    case Op::TextEqual:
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
    case Op::AllocObject: return true;
    default: return false;
    }
}

// An allocation or append with a fast path: a helper on its slow path.
bool fast_path(Op op) { return op == Op::AllocObject || op == Op::Append; }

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
    case Op::SwitchCheck:
    case Op::Guard:
    case Op::StateCall:
    case Op::WriteBack:
    case Op::Helper:
    case Op::Call:
    case Op::Return:
    case Op::Deopt: return true;
    case Op::Lift: return (in.flags & Checked) != 0;
    default: return heap_check(in.op) || fast_path(in.op);
    }
}

// An op that changes state outside the SSA values.
bool effect(const Inst& in) {
    if (heap_write(in.op)) return true;
    switch (in.op) {
    case Op::StateCall: return (in.flags & CheckReference) == 0;
    case Op::WriteBack:
    case Op::Helper:
    case Op::Call:
    case Op::Return:
    case Op::Leave:
    case Op::Deopt: return true;
    default: return false;
    }
}

// An op after which no check of the same image block may run (V5): the ones
// that change what tier 1 would re-run.
bool commits(const Inst& in) {
    if (heap_write(in.op)) return true;
    switch (in.op) {
    case Op::StateCall: return (in.flags & CheckReference) == 0;
    case Op::WriteBack:
    case Op::Helper:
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
                                  "textequal", "resultword"};
    static_assert(sizeof(names) / sizeof(names[0]) == static_cast<std::size_t>(Op::ResultWord) + 1);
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
        order();
        commit_rule();
        pointers();
        roots();
        budgets();
        floats();
        guards();
        regions();
        entries();
        return violations_;
    }

private:
    void fail(const std::string& rule, const std::string& text) { violations_.push_back(rule + ": " + text); }

    std::string at(std::uint32_t id) const {
        std::ostringstream out;
        out << "%" << id << " (" << name_of(f_.insts[id].op) << ") in block " << block_of_[id];
        return out.str();
    }

    // The values an op reads.
    std::vector<std::uint32_t> uses(const Inst& in) const {
        std::vector<std::uint32_t> list;
        for (const auto operand : in.operands) {
            if (operand != none) list.push_back(operand);
        }
        if (in.op == Op::Gather) {
            for (std::uint32_t i = 0; i < in.count; i += 2) list.push_back(f_.extras[in.extra + i]);
        } else if (in.op == Op::Phi || in.op == Op::StateCall || in.op == Op::Helper || in.op == Op::Call || fast_path(in.op) ||
                   in.op == Op::Select || in.op == Op::Return) {
            for (std::uint32_t i = 0; i < in.count; ++i) list.push_back(f_.extras[in.extra + i]);
        }
        return list;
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
        std::vector<std::vector<std::uint32_t>> predecessors(f_.blocks.size());
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            for (const auto s : f_.blocks[b].succs) predecessors[s].push_back(b);
        }
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            auto listed = f_.blocks[b].preds;
            std::sort(listed.begin(), listed.end());
            if (predecessors[b] != listed) {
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
            for (const auto v : uses(f_.insts[id])) {
                if (v >= n || block_of_[v] == none) {
                    fail("V1", "instruction " + std::to_string(id) + " reads a value that is not defined");
                    return false;
                }
            }
        }
        return good;
    }

    // --- Dominators, with every entry block a root ------------------------------

    void dominators() {
        const auto n = static_cast<std::uint32_t>(f_.blocks.size());
        root_ = n;
        // Reverse postorder from the virtual root.
        std::vector<std::uint8_t> seen(n + 1, 0);
        std::vector<std::uint32_t> order;
        std::vector<std::pair<std::uint32_t, std::size_t>> stack{{root_, 0}};
        seen[root_] = 1;
        const auto successors = [&](std::uint32_t b) -> std::vector<std::uint32_t> {
            if (b == root_) {
                std::vector<std::uint32_t> roots;
                for (const auto& entry : f_.entries) roots.push_back(entry.ir_block);
                return roots;
            }
            return f_.blocks[b].succs;
        };
        while (!stack.empty()) {
            auto& [b, next] = stack.back();
            const auto succs = successors(b);
            if (next == succs.size()) {
                order.push_back(b);
                stack.pop_back();
                continue;
            }
            const auto s = succs[next++];
            if (!seen[s]) {
                seen[s] = 1;
                stack.emplace_back(s, 0);
            }
        }
        std::reverse(order.begin(), order.end());
        number_.assign(n + 1, none);
        for (std::uint32_t i = 0; i < order.size(); ++i) number_[order[i]] = i;
        idom_.assign(n + 1, none);
        idom_[root_] = root_;
        const auto predecessors = [&](std::uint32_t b) {
            std::vector<std::uint32_t> list = f_.blocks[b].preds;
            for (const auto& entry : f_.entries) {
                if (entry.ir_block == b) list.push_back(root_);
            }
            return list;
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto b : order) {
                if (b == root_) continue;
                std::uint32_t chosen = none;
                for (const auto p : predecessors(b)) {
                    if (number_[p] == none || idom_[p] == none) continue;
                    if (chosen == none) {
                        chosen = p;
                        continue;
                    }
                    auto x = p;
                    auto y = chosen;
                    while (x != y) {
                        while (number_[x] > number_[y]) x = idom_[x];
                        while (number_[y] > number_[x]) y = idom_[y];
                    }
                    chosen = x;
                }
                if (chosen != idom_[b]) {
                    idom_[b] = chosen;
                    changed = true;
                }
            }
        }
    }

    bool reachable(std::uint32_t b) const { return number_[b] != none; }

    // Block `a` dominates block `b` (every path from an entry to b passes a).
    bool dominates(std::uint32_t a, std::uint32_t b) const {
        if (!reachable(a) || !reachable(b)) return false;
        while (b != a && b != root_) b = idom_[b];
        return b == a;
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
                for (const auto v : uses(in)) {
                    if (!available(v, b, i)) fail("V1", at(id) + " reads " + std::to_string(v) + " before it is defined");
                }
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

    void types() {
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (block_of_[id] == none || !reachable(block_of_[id])) continue;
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
                const bool ptr_eq = (in.lifted.op == lift::Opcode::Equal || in.lifted.op == lift::Opcode::NotEqual) &&
                                    in.lifted.width == 64 && !in.lifted.is_signed &&
                                    in.operands[0] != none && in.operands[1] != none &&
                                    in.operands[0] < f_.insts.size() && in.operands[1] < f_.insts.size() &&
                                    f_.insts[in.operands[0]].type.type == Type::Ptr &&
                                    f_.insts[in.operands[1]].type.type == Type::Ptr;
                if (!ptr_eq) {
                    operand_bits(in.operands[0], "its first operand");
                    operand_bits(in.operands[1], "its second operand");
                }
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
                // Word `imm` of the call it follows: the Call is its operand.
                if (in.operands[0] >= f_.insts.size() || f_.insts[in.operands[0]].op != Op::Call) {
                    fail("V2", at(id) + " is not the word of a call");
                } else if (in.imm == 0 || in.imm >= Context::max_result_words) {
                    fail("V2", at(id) + " names word " + std::to_string(in.imm));
                }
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
            case Op::Leave:
            case Op::Deopt:
                if (in.operands[0] == none || f_.insts[in.operands[0]].type.type != Type::Int ||
                    f_.insts[in.operands[0]].type.width != 64) {
                    fail("V2", at(id) + " takes a counter that is not a 64-bit integer");
                }
                if (in.op == Op::Budget && (in.flags & LoopReserve) != 0) {
                    if (in.operands[2] == none) {
                        fail("V2", at(id) + " has no loop reservation step count");
                    } else if (f_.insts[in.operands[2]].type.type != Type::Int ||
                        f_.insts[in.operands[2]].type.width != 64) {
                        fail("V2", at(id) + " reserves a step count that is not a 64-bit integer");
                    }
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
            case Op::TextEqual:
                pointer(in.operands[0], "its left text entry");
                pointer(in.operands[1], "its right text entry");
                if (in.type != ValueType{Type::Int, 1}) fail("V2", at(id) + " must produce a bool");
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
                if (in.operands[0] == none || f_.insts[in.operands[0]].type != ValueType{Type::Int, 64}) {
                    fail("V2", at(id) + " takes a counter that is not a 64-bit integer");
                }
                if (in.op == Op::Append) {
                    pointer(in.operands[1], "its list");
                    operand_bits(in.operands[2], "the value");
                }
                for (std::uint32_t j = 0; j < in.count; ++j) operand_bits(f_.extras[in.extra + j], "an argument");
                if (in.aux >= f_.exits.size()) fail("V2", at(id) + " names an exit that does not exist");
                break;
            case Op::Select:
                integer_operand(in.operands[0], "its index");
                for (std::uint32_t j = 0; j < in.count; ++j) operand_bits(f_.extras[in.extra + j], "a choice");
                break;
            case Op::StateCall:
            case Op::Helper:
            case Op::Call:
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

    // The slots (first half) and flags (second half) a write-back stores, and
    // a call's result slot, which the callee's return writes.
    void writes_of(const Inst& in, std::vector<std::uint8_t>& written) const {
        const auto count = written.size() / 2;
        if ((in.op == Op::WriteBack || fast_path(in.op)) && in.state < f_.states.size()) {
            // A write-back and the slow path of a fast path write the
            // physical frame, the last level of the chain.
            auto s = in.state;
            for (std::uint32_t depth = 0; f_.states[s].caller != none && f_.states[s].caller < f_.states.size() && depth < 64; ++depth) {
                s = f_.states[s].caller;
            }
            const auto& state = f_.states[s];
            for (std::size_t r = 0; r < count && r < state.slots.size(); ++r) {
                const auto kind = state.slots[r].kind;
                if (kind == StateSlot::Kind::Value || kind == StateSlot::Kind::Const) written[r] = 1;
                if (state.flags[r].kind != StateFlag::Kind::Unchanged) written[count + r] = 1;
            }
        } else if (in.op == Op::Call && in.aux < f_.exits.size()) {
            const auto slot = f_.exits[in.aux]->result_slot;
            if (slot != none && slot < count) written[slot] = written[count + slot] = 1;
            // The words after the first of a multi-word callee (NVR 1.7).
            const auto words = in.imm < image_.functions.size() ? image_.functions[in.imm].more_results.size() : 0;
            for (std::size_t word = 1; slot != none && word <= words && slot + word < count; ++word) {
                written[slot + word] = written[count + slot + word] = 1;
            }
        }
    }

    // For each op with a frame state, the slots and flags that may have been
    // written into the frame before it runs: a forward union over the graph
    // from the entries, in `written_before_`.
    void frame_writes() {
        const auto n = f_.blocks.size();
        const auto width = 2 * static_cast<std::size_t>(f_.slot_count);
        std::vector<std::vector<std::uint8_t>> in(n, std::vector<std::uint8_t>(width, 0));
        for (bool changed = true; changed;) {
            changed = false;
            for (std::uint32_t b = 0; b < n; ++b) {
                if (!reachable(b)) continue;
                auto current = in[b];
                for (const auto id : f_.blocks[b].insts) writes_of(f_.insts[id], current);
                for (const auto next : f_.blocks[b].succs) {
                    for (std::size_t i = 0; i < width; ++i) {
                        if (current[i] && !in[next][i]) {
                            in[next][i] = 1;
                            changed = true;
                        }
                    }
                }
            }
        }
        for (std::uint32_t b = 0; b < n; ++b) {
            if (!reachable(b)) continue;
            auto current = in[b];
            for (const auto id : f_.blocks[b].insts) {
                if (f_.insts[id].state != none) written_before_[id] = current;
                writes_of(f_.insts[id], current);
            }
        }
    }

    // --- Frame states -----------------------------------------------------------

    void states() {
        std::vector<std::uint8_t> checked_chain(f_.states.size(), 0);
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
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (block_of_[id] == none || !reachable(block_of_[id])) continue;
            if (!needs_state(in)) continue;
            if (in.state == none || in.state >= f_.states.size()) {
                fail("V3", at(id) + " has no frame state");
                continue;
            }
            // The chain, innermost first.
            std::uint32_t depth = 0;
            std::uint32_t s = in.state;
            std::uint32_t child_return_block = none;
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
                        auto it = frame_liveness_.find(state.function);
                        if (it == frame_liveness_.end() && state.function < image_.functions.size()) {
                            it = frame_liveness_.emplace(state.function, detail::FrameLiveness(image_, state.function)).first;
                        }
                        bool allowed = false;
                        if (f_.variant == Variant::SparseFrames && f_.entries.size() == 1 && it != frame_liveness_.end()) {
                            if (depth == 1) {
                                if (observing_functions_.empty()) {
                                    observing_functions_ = detail::FrameLiveness::observing_functions(image_);
                                }
                                const auto target = detail::sparse_liveness_block(
                                    image_, f_, f_.blocks[block_of_[id]], position_[id], observing_functions_);
                                allowed = target != none && it->second.dead_scalar(state.block, r) &&
                                          it->second.dead_scalar(target, r);
                            } else {
                                allowed = it->second.dead_scalar(state.block, r) &&
                                          it->second.dead_scalar(child_return_block, r);
                            }
                        }
                        if (!allowed) {
                            fail("V3", at(id) + " omits a scalar needed at its frame continuation");
                            good = false;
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
                child_return_block = state.return_block;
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
            // An entry the frame is said to hold already must not have been
            // written since the activation started.
            const auto* root = &leaf;
            for (std::uint32_t depth = 0; root->caller != none && root->caller < f_.states.size() && depth < 64; ++depth) {
                root = &f_.states[root->caller];
            }
            const auto before = written_before_.find(id);
            if (before != written_before_.end() && root->function == f_.function) {
                const auto count = before->second.size() / 2;
                for (std::size_t r = 0; r < count && r < root->slots.size(); ++r) {
                    if (root->slots[r].kind == StateSlot::Kind::Unchanged && before->second[r]) {
                        fail("V3", at(id) + " has a frame state that leaves slot " + std::to_string(r) +
                                       " unchanged after the frame's slot was written");
                    }
                    if (root->flags[r].kind == StateFlag::Kind::Unchanged && before->second[count + r]) {
                        fail("V3", at(id) + " has a frame state that leaves the flag of slot " + std::to_string(r) +
                                       " unchanged after it was written");
                    }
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
    // `wanted` selects.
    struct Liveness {
        // live-out of each block.
        std::vector<std::vector<std::uint8_t>> out;
        std::vector<std::uint32_t> index;
        std::vector<std::uint32_t> values;
    };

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
        const auto m = result.values.size();
        std::vector<std::vector<std::uint8_t>> in(n, std::vector<std::uint8_t>(m, 0));
        result.out.assign(n, std::vector<std::uint8_t>(m, 0));
        for (bool changed = true; changed && m != 0;) {
            changed = false;
            for (std::uint32_t b = static_cast<std::uint32_t>(n); b-- > 0;) {
                if (!reachable(b)) continue;
                std::vector<std::uint8_t> live(m, 0);
                for (const auto s : f_.blocks[b].succs) {
                    for (std::size_t i = 0; i < m; ++i) live[i] |= in[s][i];
                    // A phi of the successor reads the value this edge carries.
                    const auto& successor = f_.blocks[s];
                    for (std::size_t k = 0; k < successor.preds.size(); ++k) {
                        if (successor.preds[k] != b) continue;
                        for (const auto id : successor.insts) {
                            const auto& phi = f_.insts[id];
                            if (phi.op != Op::Phi) break;
                            const auto v = f_.extras[phi.extra + k];
                            if (result.index[v] != none) live[result.index[v]] = 1;
                        }
                    }
                }
                result.out[b] = live;
                const auto& insts = f_.blocks[b].insts;
                for (std::size_t k = insts.size(); k-- > 0;) {
                    const auto& inst = f_.insts[insts[k]];
                    if (result.index[insts[k]] != none) live[result.index[insts[k]]] = 0;
                    if (inst.op == Op::Phi) continue;
                    for (const auto v : uses(inst)) {
                        if (result.index[v] != none) live[result.index[v]] = 1;
                    }
                    if (inst.state != none) {
                        for (const auto v : state_values(inst.state)) {
                            if (result.index[v] != none) live[result.index[v]] = 1;
                        }
                    }
                }
                if (live != in[b]) {
                    in[b] = live;
                    changed = true;
                }
            }
        }
        return result;
    }

    std::vector<std::uint32_t> state_values(std::uint32_t s) const {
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

    // The values live just after instruction `k` of block `b` (excluding the
    // value it defines), for the wanted values.
    std::vector<std::uint32_t> live_after(const Liveness& live, std::uint32_t b, std::size_t k) const {
        auto current = live.out[b];
        const auto& insts = f_.blocks[b].insts;
        for (std::size_t i = insts.size(); i-- > k + 1;) {
            const auto& inst = f_.insts[insts[i]];
            if (live.index[insts[i]] != none) current[live.index[insts[i]]] = 0;
            if (inst.op == Op::Phi) continue;
            for (const auto v : uses(inst)) {
                if (live.index[v] != none) current[live.index[v]] = 1;
            }
            if (inst.state != none) {
                for (const auto v : state_values(inst.state)) {
                    if (live.index[v] != none) current[live.index[v]] = 1;
                }
            }
        }
        std::vector<std::uint32_t> list;
        for (std::size_t i = 0; i < current.size(); ++i) {
            if (current[i] && live.values[i] != insts[k]) list.push_back(live.values[i]);
        }
        return list;
    }

    void pointers() {
        const auto is_ptr = [](const Inst& in) { return in.type.type == Type::Ptr; };
        bool any = false;
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            if (block_of_[id] != none && is_ptr(f_.insts[id])) any = true;
        }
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
            if (in.state != none) {
                for (const auto v : state_values(in.state)) {
                    if (v < f_.insts.size() && is_ptr(f_.insts[v])) {
                        fail("V6", at(id) + " has a frame state that names a pointer");
                        break;
                    }
                }
            }
        }
        if (!any) return;
        const auto live = liveness(is_ptr);
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            if (!reachable(b)) continue;
            const auto& insts = f_.blocks[b].insts;
            for (std::size_t k = 0; k < insts.size(); ++k) {
                // A Widen moves the elements of an array or list: no data
                // pointer read before it is used after it.
                if (f_.insts[insts[k]].op == Op::Widen) {
                    for (const auto v : live_after(live, b, k)) {
                        if (f_.insts[v].op == Op::LoadData) {
                            fail("V6", "data pointer %" + std::to_string(v) + " is live across " + at(insts[k]));
                        }
                    }
                }
                if (!safepoint(f_.insts[insts[k]])) continue;
                for (const auto v : live_after(live, b, k)) {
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
        const auto is_ref = [](const Inst& in) {
            return in.type.type == Type::Ref && in.op != Op::RunConst && (in.op != Op::Const || in.imm != 0);
        };
        bool any = false;
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            if (block_of_[id] != none && is_ref(f_.insts[id])) any = true;
        }
        if (!any) return;
        const auto live = liveness(is_ref);
        const auto frame_slot = frame_slots();
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            if (!reachable(b)) continue;
            const auto& insts = f_.blocks[b].insts;
            for (std::size_t k = 0; k < insts.size(); ++k) {
                const auto& in = f_.insts[insts[k]];
                if (in.op != Op::Helper && in.op != Op::Call && !fast_path(in.op)) continue;
                if (in.state == none || in.state >= f_.states.size()) continue;
                // The values the state writes into the frames.
                std::vector<std::uint32_t> named;
                for (std::uint32_t s = in.state, depth = 0; s < f_.states.size() && depth < 64; s = f_.states[s].caller, ++depth) {
                    const auto& state = f_.states[s];
                    for (std::uint32_t r = 0; r < state.slots.size(); ++r) {
                        if (state.slots[r].kind == StateSlot::Kind::Value && state.slots[r].value < f_.insts.size()) {
                            named.push_back(static_cast<std::uint32_t>(state.slots[r].value));
                        }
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
                // A phi whose operands are one value (or itself) is that value
                // (inlining leaves such phis for the passes to remove).
                const auto same_value = [&](std::uint32_t v) {
                    for (std::uint32_t depth = 0; depth < 64 && v < f_.insts.size() && f_.insts[v].op == Op::Phi; ++depth) {
                        const auto& phi = f_.insts[v];
                        std::uint32_t only = none;
                        for (std::uint32_t j = 0; j < phi.count; ++j) {
                            const auto operand = f_.extras[phi.extra + j];
                            if (operand == v || operand == only) continue;
                            if (only != none) return v;
                            only = operand;
                        }
                        if (only == none) return v;
                        v = only;
                    }
                    return v;
                };
                std::vector<std::uint32_t> canonical_named;
                for (const auto v : live_after(live, b, k)) {
                    if (std::find(named.begin(), named.end(), v) != named.end()) continue;
                    // An inlined frame can name an earlier phi on the same
                    // chain. Canonicalize its values on the first alias check
                    // and reuse them for the rest of this safepoint.
                    if (!named.empty()) {
                        if (canonical_named.empty()) {
                            canonical_named.reserve(named.size());
                            for (const auto id : named) canonical_named.push_back(same_value(id));
                            std::sort(canonical_named.begin(), canonical_named.end());
                        }
                        if (std::binary_search(canonical_named.begin(), canonical_named.end(), same_value(v))) continue;
                    }
                    // The frame already holds an unchanged slot's value.
                    const auto written = written_before_.find(insts[k]);
                    if (frame_slot[v] != none && physical.caller == none && frame_slot[v] < physical.slots.size() &&
                        physical.slots[frame_slot[v]].kind == StateSlot::Kind::Unchanged &&
                        written != written_before_.end() && !written->second[frame_slot[v]]) {
                        continue;
                    }
                    fail("V7", "reference %" + std::to_string(v) + " is live across " + at(insts[k]) +
                                   " but no frame holds it");
                }
            }
        }
    }

    // --- V8: budgets --------------------------------------------------------------------

    const Inst* lifted(std::uint32_t id, lift::Opcode op, unsigned width, bool is_signed) const {
        if (id == none) return nullptr;
        const auto& in = f_.insts[id];
        return in.op == Op::Lift && in.lifted.op == op && in.lifted.width == width &&
                       in.lifted.is_signed == is_signed ? &in : nullptr;
    }

    bool literal(std::uint32_t id, std::uint64_t value) const {
        return id != none && f_.insts[id].op == Op::Const && f_.insts[id].imm == value;
    }

    // Find the largest C + K charge on a single trip. Every path inside the
    // reservation must reach the latch before exiting or repeating.
    std::uint64_t loop_trip_cost(std::uint32_t header, std::uint32_t latch,
                                 const std::vector<std::uint64_t>& weight) const {
        std::vector<std::uint8_t> visit(f_.blocks.size(), 0);
        std::vector<std::uint64_t> cost(f_.blocks.size(), 0);
        std::vector<std::pair<std::uint32_t, std::size_t>> work{{header, 0}};
        visit[header] = 1;
        while (!work.empty()) {
            auto& [b, next] = work.back();
            const auto& block = f_.blocks[b];
            if (b != latch && next < block.succs.size()) {
                const auto s = block.succs[next++];
                if (visit[s] == 1 || !dominates(header, s)) return 0;
                if (visit[s] == 0) {
                    visit[s] = 1;
                    work.emplace_back(s, 0);
                }
                continue;
            }
            if (block.succs.empty()) return 0;
            for (const auto id : block.insts) {
                const auto op = f_.insts[id].op;
                if (op == Op::Budget || op == Op::Widen || safepoint(f_.insts[id])) return 0;
            }
            std::uint64_t tail = 0;
            if (b != latch) {
                for (const auto s : block.succs) tail = std::max(tail, cost[s]);
            }
            if (weight[b] > max_loop_reserve_steps_per_trip - tail) return 0;
            cost[b] = weight[b] + tail;
            visit[b] = 2;
            work.pop_back();
        }
        return cost[header];
    }

    bool verifies_loop_reserve(std::uint32_t header, std::uint32_t reserve, std::uint32_t latch,
                               std::uint32_t budget, const std::vector<std::uint64_t>& weight) const {
        using lift::Opcode;
        const auto& entry = f_.blocks[reserve];
        const auto& back = f_.blocks[latch];
        const auto& checkpoint = f_.insts[budget];
        if (checkpoint.state >= f_.states.size()) return false;
        const auto& resume = f_.states[checkpoint.state];
        if (!resume.loop_preflight || resume.blocks != checkpoint.operands[0] || resume.kernel_steps != checkpoint.operands[1])
            return false;
        if (!dominates(reserve, header) || entry.preds.size() != 1 || entry.succs.size() != 1 ||
            entry.succs.front() != header || f_.insts[entry.insts.back()].op != Op::Jump || back.succs.size() != 2 ||
            back.succs.front() != header || back.succs.back() == header || f_.insts[back.insts.back()].op != Op::Branch) return false;
        const auto setup = entry.preds.front();
        const auto& prepare = f_.blocks[setup];
        if (!dominates(setup, reserve) || prepare.preds.size() != 1 || prepare.succs.size() != 1 ||
            prepare.succs.front() != reserve || f_.insts[prepare.insts.back()].op != Op::Jump) return false;
        const auto pre = prepare.preds.front();
        const auto& before = f_.blocks[pre];
        if (!dominates(pre, setup) || before.succs.empty() || before.succs.front() != setup) return false;

        // Recover the actual recurrence and compare from the backedge, and
        // use the seed on the reserved entry edge of that same phi.
        const auto end = f_.insts[back.insts.back()].operands[0];
        if (end == none) return false;
        const auto& cmp = f_.insts[end];
        const auto cmp_op = cmp.lifted.op;
        const auto width = cmp.lifted.width;
        const bool sign = cmp.lifted.is_signed;
        const bool inclusive = cmp_op == Opcode::LessEqual;
        if (cmp.op != Op::Lift || (!inclusive && cmp_op != Opcode::Less) || width == 0 || width > 64) return false;
        const auto next = cmp.operands[0];
        const auto limit = cmp.operands[1];
        if (next == none || limit == none || !dominates(block_of_[limit], pre)) return false;
        const auto& add = f_.insts[next];
        if (add.op != Op::Lift || add.lifted.width != width || add.type != ValueType{Type::Int, width} ||
            (add.lifted.op != Opcode::Add && add.lifted.op != Opcode::AddWrapping)) return false;
        const auto iv = literal(add.operands[1], 1) ? add.operands[0] :
                        literal(add.operands[0], 1) ? add.operands[1] : none;
        if (iv == none || block_of_[iv] != header || f_.insts[iv].op != Op::Phi) return false;
        const auto& phi = f_.insts[iv];
        const auto& preds = f_.blocks[header].preds;
        const auto entry_index = preds.front() == reserve ? 0 : 1;
        if (phi.count != 2 || phi.type != ValueType{Type::Int, width} ||
            f_.extras[phi.extra + 1 - entry_index] != next) return false;
        const auto seed = f_.extras[phi.extra + entry_index];
        if (!loop_endpoint_fits(f_.insts[seed], width) || !loop_endpoint_fits(f_.insts[limit], width)) return false;

        // The same comparison admits the first trip. Folding may have
        // replaced it with a Jump when both endpoints are constant.
        const auto& first = f_.insts[before.insts.back()];
        const bool constant_endpoints = f_.insts[seed].op == Op::Const && f_.insts[limit].op == Op::Const;
        const auto evaluate = [](const lift::Instruction& op, std::uint64_t a, std::uint64_t b) {
            bool failed = false;
            return lift::evaluate(op, a, b, failed);
        };
        const bool positive = constant_endpoints && evaluate(cmp.lifted, f_.insts[seed].imm, f_.insts[limit].imm) != 0;
        if (first.op == Op::Branch) {
            const auto* test = lifted(first.operands[0], cmp_op, width, sign);
            if (!test || test->operands[0] != seed || test->operands[1] != limit ||
                before.succs.back() == setup) return false;
        } else if (first.op != Op::Jump || !positive) {
            return false;
        }

        const auto has_guard = [&](auto matches) {
            for (const auto id : prepare.insts) {
                const auto& in = f_.insts[id];
                if (in.op == Op::Guard && matches(in.operands[0])) return true;
            }
            return false;
        };
        const auto amount = checkpoint.operands[2];
        if (amount == none) return false;
        // A folded failing guard always deoptimizes before this reservation.
        if (has_guard([&](std::uint32_t v) { return literal(v, 0); })) return true;
        if (inclusive) {
            // iv + 1 must remain representable even when iv == limit.
            const auto max = lift::mask_of(width - (sign ? 1 : 0));
            auto less = cmp.lifted;
            less.op = Opcode::Less;
            const bool safe_limit = f_.insts[limit].op == Op::Const && evaluate(less, f_.insts[limit].imm, max) != 0;
            if (!safe_limit && !has_guard([&](std::uint32_t v) {
                    const auto* test = lifted(v, Opcode::Less, width, sign);
                    return test && test->operands[0] == limit && literal(test->operands[1], max);
                })) return false;
        }

        const auto per_trip = loop_trip_cost(header, latch, weight);
        if (per_trip == 0) return false;
        lift::Instruction convert;
        convert.op = Opcode::ConvertInteger;
        convert.width = width;
        convert.is_signed = sign;
        convert.to_width = 64;
        convert.to_signed = sign;
        if (f_.insts[amount].op == Op::Const) {
            if (!positive) return false;
            const auto trips = evaluate(convert, f_.insts[limit].imm, 0) - evaluate(convert, f_.insts[seed].imm, 0) + inclusive;
            return trips > 0 && trips <= max_loop_reserve_trips && f_.insts[amount].imm >= trips * per_trip;
        }

        const auto* product = lifted(amount, Opcode::Multiply, 64, false);
        if (!product) return false;
        const auto factor = product->operands[1];
        if (factor == none || f_.insts[factor].op != Op::Const || f_.insts[factor].imm < per_trip ||
            f_.insts[factor].imm > max_loop_reserve_steps_per_trip) return false;
        const auto trips = product->operands[0];
        if (trips == none) return false;
        if (!has_guard([&](std::uint32_t v) {
                const auto* test = lifted(v, Opcode::LessEqual, 64, false);
                return test && test->operands[0] == trips && literal(test->operands[1], max_loop_reserve_trips);
            })) return false;
        auto difference = trips;
        if (inclusive) {
            const auto* increment = lifted(trips, Opcode::AddWrapping, 64, false);
            if (!increment || !literal(increment->operands[1], 1)) return false;
            difference = increment->operands[0];
        }
        const auto* subtract = lifted(difference, Opcode::SubtractWrapping, 64, false);
        const auto widened = [&](std::uint32_t v, std::uint32_t source) {
            if (width == 64 && v == source) return true;
            if (f_.insts[source].op == Op::Const && literal(v, evaluate(convert, f_.insts[source].imm, 0))) return true;
            const auto* cast = lifted(v, Opcode::ConvertInteger, width, sign);
            return cast && cast->lifted.to_width == 64 && cast->lifted.to_signed == sign && cast->operands[0] == source;
        };
        return subtract && widened(subtract->operands[0], limit) && widened(subtract->operands[1], seed);
    }

    void budgets() {
        const auto n = f_.blocks.size();
        std::vector<std::uint64_t> weight(n, 0);
        std::vector<std::uint32_t> starts(n, none);
        for (std::uint32_t b = 0; b < n; ++b) {
            for (const auto id : f_.blocks[b].insts) {
                const auto& in = f_.insts[id];
                const auto charge = in.op == Op::CounterAdd ? in.imm : in.op == Op::Return ? 1 : 0;
                if (charge > std::numeric_limits<std::uint64_t>::max() - weight[b]) {
                    fail("V8", at(id) + " overflows the step count within its block");
                    return;
                }
                weight[b] += charge;
            }
            for (const auto id : f_.blocks[b].insts) {
                if (f_.insts[id].op == Op::Phi) continue;
                if (f_.insts[id].op == Op::Budget) starts[b] = id;
                break;
            }
        }
        std::vector<std::uint8_t> reserved_ok(n, 0);
        for (std::uint32_t b = 0; b < n; ++b) {
            if (!reachable(b) || !f_.blocks[b].budget_reserved) continue;
            const auto& preds = f_.blocks[b].preds;
            if (preds.size() == 2 && dominates(b, preds[0]) != dominates(b, preds[1])) {
                const auto latch_index = dominates(b, preds[0]) ? 0 : 1;
                const auto preheader = preds[1 - latch_index];
                const auto budget = starts[preheader];
                if (budget != none && (f_.insts[budget].flags & LoopReserve) != 0 &&
                    verifies_loop_reserve(b, preheader, preds[latch_index], budget, weight)) {
                    reserved_ok[b] = 1;
                    continue;
                }
            }
            fail("V8", "reserved loop header b" + std::to_string(b) + " lacks a LoopReserve that covers its trips");
        }
        const auto cut = [&](std::uint32_t from, std::uint32_t to) {
            return starts[to] != none || (reserved_ok[to] != 0 && dominates(to, from));
        };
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
                        if (!cut(b, s) && state[s] == 2) best = std::max(best, longest[s]);
                    }
                    if (best > std::numeric_limits<std::uint64_t>::max() - weight[b]) {
                        fail("V8", "the step count to the next Budget overflows");
                        return;
                    }
                    longest[b] = weight[b] + best;
                    state[b] = 2;
                    stack.pop_back();
                    continue;
                }
                const auto s = succs[next++];
                if (cut(b, s)) continue;
                if (state[s] == 1) cycle = true;
                else if (state[s] == 0) {
                    state[s] = 1;
                    stack.emplace_back(s, 0);
                }
            }
        }
        if (cycle) fail("V8", "a cycle of the control-flow graph has no Budget");
        for (std::uint32_t b = 0; b < n; ++b) {
            if (!reachable(b)) continue;
            for (const auto id : f_.blocks[b].insts) {
                const auto& in = f_.insts[id];
                if (in.op == Op::Budget && in.imm < longest[b]) {
                    fail("V8", at(id) + " covers " + std::to_string(in.imm) + " blocks, the longest run to the next Budget is " +
                                   std::to_string(longest[b]));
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
                for (const auto position : detail::value_positions(in)) {
                    const auto v = detail::operand_value(f_, in, position);
                    if (v >= classes.size()) continue;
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
                }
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
    // the entry's length (detail::changes_lengths).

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
            if (check.op != Op::Guard && (!element || check.op != Op::CheckIndex)) {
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
            if (element) {
                const auto change = length_change_between(in.guard, id);
                if (change != none) {
                    fail("V10", at(id) + " is reached from its check %" + std::to_string(in.guard) + " through %" +
                                    std::to_string(change) + ", which may change the entry's length");
                }
            }
        }
    }

    // The first op on some path from `from` to `to` (which `from` dominates)
    // that may change an entry's length (detail::changes_lengths), or none.
    // A path that returns to `from`'s block passes `from` again, so within
    // one block only the ops between the two count.
    std::uint32_t length_change_between(std::uint32_t from, std::uint32_t to) const {
        const auto from_block = block_of_[from];
        const auto to_block = block_of_[to];
        const auto scan = [&](std::uint32_t b, std::size_t begin, std::size_t end) -> std::uint32_t {
            const auto& insts = f_.blocks[b].insts;
            for (auto k = begin; k < end && k < insts.size(); ++k) {
                if (detail::changes_lengths(f_.insts[insts[k]])) return insts[k];
            }
            return none;
        };
        if (from_block == to_block) return scan(to_block, position_[from] + 1, position_[to]);
        if (const auto hit = scan(to_block, 0, position_[to]); hit != none) return hit;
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

    // --- V11: storage regions (NVR 1.7) ------------------------------------------------------
    //
    // A storage region operation runs as a Helper of the program's own frame, through the
    // reference state that keeps the task's regions: never as a state call or a fast path, and
    // never inside an inlined callee, whose frame a region would outlive. A program that enters
    // one is marked, so that its Return goes through the return helper, which releases it.

    void regions() {
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (block_of_[id] == none || !reachable(block_of_[id])) continue;
            if (in.op != Op::Helper && in.op != Op::StateCall && in.op != Op::AllocObject && in.op != Op::Append) continue;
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
        case Op::LoadVersion: return kind == EntryKind::List;
        default: return true;
        }
    }

    void entries() {
        std::vector<std::vector<std::uint32_t>> kinds(f_.insts.size());
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (in.op == Op::CheckKind && in.operands[0] != none && in.operands[0] < f_.insts.size() &&
                block_of_[id] != none) {
                kinds[in.operands[0]].push_back(id);
            }
        }
        for (std::uint32_t id = 0; id < f_.insts.size(); ++id) {
            const auto& in = f_.insts[id];
            if (block_of_[id] == none || !reachable(block_of_[id])) continue;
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
            const auto entry = in.operands[0];
            if (entry == none || entry >= f_.insts.size() || f_.insts[entry].op != Op::Lookup ||
                (f_.insts[entry].imm & 1U) != 0) {
                fail("V12", at(id) + " reads an entry that is not a lookup that deoptimizes for nil");
                continue;
            }
            if (in.op == Op::LoadTag) continue;
            const auto words = in.op == Op::CheckInit ? none : in.aux;
            const bool checked = std::any_of(kinds[entry].begin(), kinds[entry].end(), [&](std::uint32_t k) {
                const auto& test_id = f_.insts[k].imm;
                return test_id < f_.type_tests.size() && available(k, block_of_[id], position_[id]) &&
                       kind_admits(in.op, f_.type_tests[test_id], in.imm, words);
            });
            if (!checked) {
                fail("V12", at(id) + " has no dominating kind check of entry %" + std::to_string(entry) +
                                " that admits only entries with the words it accesses");
            }
        }
    }

    const nvr::Image& image_;
    const Function& f_;
    std::vector<std::string> violations_;
    std::vector<std::uint32_t> block_of_;
    std::vector<std::uint32_t> position_;
    std::vector<std::uint32_t> idom_;
    std::vector<std::uint32_t> number_;
    std::map<std::uint32_t, std::vector<std::uint8_t>> written_before_;
    std::map<std::uint32_t, detail::FrameLiveness> frame_liveness_;
    std::vector<std::uint8_t> observing_functions_;
    std::uint32_t root_ = 0;
};

} // namespace

std::vector<std::string> verify(const nvr::Image& image, const Function& function) {
    return Verifier(image, function).run();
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
