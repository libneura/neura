#include "nil_proof.hpp"

#include "integer_folding.hpp"

#include "neura-ir/dispatch.hpp"
#include "neura-ir/module_dispatch.hpp"
#include "neura-ir/reference_storage.hpp"
#include "neura-ir/tags.hpp"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>

namespace neura::optimization {
namespace {

// A slot that holds the tag of a one-word optional slot, as specialization
// reads it from a nil test: `(subject == nil) ? absent : present`.
// Two integers of one format, compared by value: a literal's text is not
// canonical (`00`, `-0`, a forged spelling), so it never decides.
bool same_value(const IntegerConstant& left, const IntegerConstant& right) {
    return left.format.bits == right.format.bits && left.format.is_signed == right.format.is_signed &&
           compare(left, right) == 0;
}

struct Tag {
    SymbolId subject = no_symbol;
    IntegerConstant absent;
    IntegerConstant present;
    bool operator==(const Tag& other) const {
        return subject == other.subject && same_value(absent, other.absent) && same_value(present, other.present);
    }
};

struct Flow {
    std::set<SymbolId> non_nil;
    std::map<SymbolId, Tag> tags;
    bool reachable = true;

    void forget() {
        non_nil.clear();
        tags.clear();
    }
};

Flow join(Flow first, Flow second) {
    if (!first.reachable) return second;
    if (!second.reachable) return first;
    std::erase_if(first.non_nil, [&](SymbolId id) { return !second.non_nil.contains(id); });
    std::erase_if(first.tags, [&](const auto& entry) {
        const auto other = second.tags.find(entry.first);
        return other == second.tags.end() || !(other->second == entry.second);
    });
    return first;
}

struct Condition {
    Flow yes;
    Flow no;
};

// What writes a function's frame slots: a Store to a slot, and its
// Initialize statements, by the loops around them. Nothing else in
// executable IR writes a slot, so a call cannot change one.
struct Writes {
    std::unordered_set<SymbolId> stored;
    std::unordered_map<SymbolId, std::unordered_set<const IrNode*>> initialized_in_loops;
};

struct Body {
    SymbolId owner;
    bool record_proofs;
    const Writes* writes = nullptr;
    bool saw_return = false;
    bool all_returns_proved = true;
};

bool class_reference(const IrType& type) {
    return type.kind == TypeKind::Object && !is_primitive_reference(type);
}

class Analysis {
public:
    Analysis(const IrProgram& program, std::unordered_set<const IrNode*>& proved,
             std::unordered_set<const IrNode*>& redundant)
        : program_(program), proved_(proved), redundant_(redundant) {
        for (const auto& body : program_.bodies) bodies_.emplace(body.owner, &body);
    }

    void run(const IrBody& body) {
        Body scan{body.owner, true, &writes(body)};
        Flow flow;
        region(body.instructions, flow, scan);
    }

private:
    const IrProgram& program_;
    std::optional<ModuleDispatch> modules_;
    std::optional<DispatchTargets> dispatch_;
    std::unordered_set<const IrNode*>& proved_;
    std::unordered_set<const IrNode*>& redundant_;
    std::unordered_map<SymbolId, const IrBody*> bodies_;
    std::unordered_map<const IrBody*, Writes> writes_;
    std::unordered_map<SymbolId, bool> results_;
    std::size_t summary_depth_ = 0;

    bool valid(SymbolId id) const { return id < program_.symbols.size(); }

    const Writes& writes(const IrBody& body) {
        const auto found = writes_.find(&body);
        if (found != writes_.end()) return found->second;
        auto& result = writes_[&body];
        std::vector<const IrNode*> loops;
        const std::function<void(const IrNode&)> walk = [&](const IrNode& node) {
            if (node.op == IrOp::Store && !node.operands.empty() && node.operands.front().op == IrOp::Load)
                result.stored.insert(node.operands.front().symbol);
            if (node.op == IrOp::Initialize) {
                auto& inside = result.initialized_in_loops[node.symbol];
                inside.insert(loops.begin(), loops.end());
            }
            if (node.op == IrOp::Loop) loops.push_back(&node);
            for (const auto* region : {&node.operands, &node.body, &node.alternative})
                for (const auto& child : *region) walk(child);
            if (node.op == IrOp::Loop) loops.pop_back();
        };
        for (const auto& node : body.instructions) walk(node);
        return result;
    }

    // The facts that hold at every iteration of `loop` and after it: those of
    // slots that the function never stores to and that no Initialize inside
    // the loop writes again.
    static Flow loop_invariant(const Flow& entry, const IrNode& loop, const Body& scan) {
        Flow kept;
        if (!scan.writes) return kept;
        const auto invariant = [&](SymbolId id) {
            if (scan.writes->stored.contains(id)) return false;
            const auto found = scan.writes->initialized_in_loops.find(id);
            return found == scan.writes->initialized_in_loops.end() || !found->second.contains(&loop);
        };
        for (const auto id : entry.non_nil)
            if (invariant(id)) kept.non_nil.insert(id);
        for (const auto& [id, tag] : entry.tags)
            if (invariant(id) && invariant(tag.subject)) kept.tags.emplace(id, tag);
        return kept;
    }

    // `(L == nil) ? a : b`, with L a reference slot of this function and a
    // and b integers of the select's type whose values differ, read as
    // constant folding reads them: the tag of the optional L.
    std::optional<Tag> tag_of(const IrNode& value, const Body& scan) const {
        if (value.op != IrOp::SelectValue || value.operands.size() != 1 || value.body.size() != 1 ||
            value.alternative.size() != 1 || value.body.front().type != value.type ||
            value.alternative.front().type != value.type)
            return std::nullopt;
        const auto absent = integer_constant(value.body.front());
        const auto present = integer_constant(value.alternative.front());
        if (!absent || !present || same_value(*absent, *present)) return std::nullopt;
        const auto& test = value.operands.front();
        if (test.op != IrOp::Binary || test.text != "==" || test.operands.size() != 2 || test.operands[1].op != IrOp::Nil)
            return std::nullopt;
        const auto subject = reference_load(test.operands[0], scan);
        if (subject == no_symbol) return std::nullopt;
        return Tag{subject, *absent, *present};
    }

    // A write of `binding`: its facts, and the tags it holds or is the
    // subject of, end; `value` may make it a new tag.
    void written(Flow& flow, SymbolId binding, const IrNode* value, const Body& scan) const {
        std::erase_if(flow.tags,
                      [&](const auto& entry) { return entry.first == binding || entry.second.subject == binding; });
        if (!value) return;
        if (const auto tag = tag_of(*value, scan); tag && tag->subject != binding) flow.tags.emplace(binding, *tag);
    }

    // `if (L == nil) fail` with L a slot of this function.
    SymbolId trap_test(const IrNode& node, const Body& scan) const {
        if (node.op != IrOp::Branch || node.operands.size() != 1 || !node.alternative.empty() ||
            node.body.size() != 1 || node.body.front().op != IrOp::Fail)
            return no_symbol;
        const auto& test = node.operands.front();
        if (test.op != IrOp::Binary || test.text != "==" || test.operands.size() != 2) return no_symbol;
        if (test.operands[1].op == IrOp::Nil) return reference_load(test.operands[0], scan);
        if (test.operands[0].op == IrOp::Nil) return reference_load(test.operands[1], scan);
        return no_symbol;
    }

    bool frame_slot(SymbolId id, const Body& scan) const {
        if (!valid(id)) return false;
        const auto& item = program_.symbols[id];
        return item.owner == scan.owner &&
            (item.kind == SymbolKind::Local || item.kind == SymbolKind::Parameter);
    }

    SymbolId frame_load(const IrNode& node, const Body& scan) const {
        if (node.op != IrOp::Load || !node.operands.empty() || !node.body.empty() ||
            !node.alternative.empty() || !frame_slot(node.symbol, scan) ||
            node.type != program_.symbols[node.symbol].type) return no_symbol;
        return node.symbol;
    }

    SymbolId reference_load(const IrNode& node, const Body& scan) const {
        return class_reference(node.type) ? frame_load(node, scan) : no_symbol;
    }

    SymbolId target(const IrNode& node) {
        if (node.op == IrOp::Call) return node.symbol;
        if (node.op != IrOp::VirtualCall || node.operands.empty() || !valid(node.symbol)) return no_symbol;
        const auto& receiver = node.operands.front().type;
        if (receiver.kind == TypeKind::Module) {
            if (!modules_) modules_.emplace(program_);
            return modules_->target(node);
        }
        if (!class_reference(receiver) || !valid(receiver.symbol)) return no_symbol;
        const auto& method = program_.symbols[node.symbol];
        const auto& cls = program_.symbols[receiver.symbol];
        const bool final_class = cls.kind == SymbolKind::Class && has_tag(cls, TagId::Final);
        const bool final_method = valid(method.owner) && program_.symbols[method.owner].kind == SymbolKind::Class &&
            has_tag(method, TagId::Final);
        if (!final_class && !final_method) return no_symbol;
        if (!dispatch_) dispatch_.emplace(program_);
        const auto candidates = dispatch_->of(node);
        return candidates.size() == 1 && candidates.front() == node.symbol ? node.symbol : no_symbol;
    }

    bool proved_result(SymbolId id) {
        if (!valid(id) || summary_depth_ >= 64) return false;
        if (const auto cached = results_.find(id); cached != results_.end()) return cached->second;
        const auto& function = program_.symbols[id];
        const auto body = bodies_.find(id);
        if (function.kind != SymbolKind::Function || !function.has_body || function.external ||
            !class_reference(function.type) || body == bodies_.end()) return false;

        // Seed recursive calls with no proof. Analyze the actual executable
        // body with all incoming parameters unknown.
        results_.emplace(id, false);
        ++summary_depth_;
        Body scan{id, false, &writes(*body->second)};
        Flow flow;
        region(body->second->instructions, flow, scan);
        --summary_depth_;
        return results_.at(id) = scan.saw_return && scan.all_returns_proved && !flow.reachable;
    }

    bool region(const std::vector<IrNode>& nodes, Flow& flow, Body& scan) {
        bool proved = false;
        bool cleanup = false;
        for (const auto& node : nodes) {
            if (!flow.reachable) break;
            cleanup = cleanup || node.op == IrOp::Cleanup;
            proved = visit(node, flow, scan);
        }
        // Deferred work runs at scope exit. Its body is analyzed by neither
        // the current flow nor the result prover.
        if (cleanup) {
            flow.forget();
            proved = false;
        }
        return proved;
    }

    Condition condition(const IrNode& test, Flow flow, Body& scan) {
        if (test.op == IrOp::Boolean) {
            if (test.text == "true") return {std::move(flow), {{}, {}, false}};
            if (test.text == "false") return {{{}, {}, false}, std::move(flow)};
        }
        if (test.op == IrOp::Unary && test.text == "!" && test.operands.size() == 1) {
            auto inner = condition(test.operands.front(), std::move(flow), scan);
            return {std::move(inner.no), std::move(inner.yes)};
        }
        if (test.op == IrOp::ShortCircuit) {
            if (test.operands.size() == 1 && test.body.size() == 1 && test.text == "&&") {
                auto left = condition(test.operands.front(), std::move(flow), scan);
                auto right = condition(test.body.front(), std::move(left.yes), scan);
                return {std::move(right.yes), join(std::move(left.no), std::move(right.no))};
            }
            if (test.operands.size() == 1 && test.body.size() == 1 && test.text == "||") {
                auto left = condition(test.operands.front(), std::move(flow), scan);
                auto right = condition(test.body.front(), std::move(left.no), scan);
                return {join(std::move(left.yes), std::move(right.yes)), std::move(right.no)};
            }
            flow.forget();
            return {flow, std::move(flow)};
        }

        visit(test, flow, scan);
        Condition edges{flow, std::move(flow)};
        if (test.op == IrOp::ClassIs && test.operands.size() == 1) {
            if (const auto subject = reference_load(test.operands.front(), scan); subject != no_symbol)
                edges.yes.non_nil.insert(subject);
        } else if (test.op == IrOp::Binary && (test.text == "==" || test.text == "!=") &&
                   test.operands.size() == 2) {
            const auto& left = test.operands.front();
            const auto& right = test.operands.back();
            const auto subject = left.op == IrOp::Nil ? reference_load(right, scan)
                               : right.op == IrOp::Nil ? reference_load(left, scan) : no_symbol;
            // `T == k` or `T != k` of a tag T of L, k one of its two values:
            // the edge on which T is L's present value proves L.
            const auto tested = left.op == IrOp::Integer ? frame_load(right, scan)
                              : right.op == IrOp::Integer ? frame_load(left, scan) : no_symbol;
            const auto& value = left.op == IrOp::Integer ? left : right;
            if (const auto tag = edges.yes.tags.find(tested); tested != no_symbol && tag != edges.yes.tags.end()) {
                const bool equal = test.text == "==";
                Flow* present = nullptr;
                // k is read by value at its own type, which is the tag's: a
                // k that does not parse, does not fit, or has another format
                // decides nothing.
                if (const auto k = integer_constant(value)) {
                    if (same_value(*k, tag->second.present)) present = equal ? &edges.yes : &edges.no;
                    if (same_value(*k, tag->second.absent)) present = equal ? &edges.no : &edges.yes;
                }
                if (present) present->non_nil.insert(tag->second.subject);
            }
            if (subject != no_symbol) {
                auto& present = test.text == "!=" ? edges.yes : edges.no;
                auto& absent = test.text == "!=" ? edges.no : edges.yes;
                // A slot already known present never takes the nil edge.
                const bool known = present.non_nil.contains(subject);
                present.non_nil.insert(subject);
                if (known) {
                    absent = Flow{{}, {}, false};
                } else {
                    absent.non_nil.erase(subject);
                }
            }
        }
        return edges;
    }

    bool visit(const IrNode& node, Flow& flow, Body& scan) {
        if (!flow.reachable) return false;
        const auto proved = transfer(node, flow, scan) && flow.reachable && class_reference(node.type);
        if (proved && scan.record_proofs) proved_.insert(&node);
        return proved;
    }

    bool transfer(const IrNode& node, Flow& flow, Body& scan) {
        switch (node.op) {
        case IrOp::Block:
        case IrOp::ScopedValue:
        case IrOp::ComparisonChain:
            return region(node.body, flow, scan);
        case IrOp::TaskScope:
            flow.forget();
            region(node.body, flow, scan);
            flow.forget();
            return false;
        case IrOp::Branch:
        case IrOp::SelectValue: {
            auto edges = condition(node.operands.front(), std::move(flow), scan);
            if (scan.record_proofs && !edges.yes.reachable && edges.no.reachable && trap_test(node, scan) != no_symbol)
                redundant_.insert(&node);
            const bool yes = region(node.body, edges.yes, scan) || !edges.yes.reachable;
            const bool no = region(node.alternative, edges.no, scan) || !edges.no.reachable;
            flow = join(std::move(edges.yes), std::move(edges.no));
            return node.op == IrOp::SelectValue && yes && no;
        }
        case IrOp::ShortCircuit: {
            auto edges = condition(node, std::move(flow), scan);
            flow = join(std::move(edges.yes), std::move(edges.no));
            return false;
        }
        case IrOp::Loop: {
            // Forget the incoming state at the loop head, but for the facts
            // nothing in the loop or the function can change. This covers
            // the first entry, every back edge, and writes along break edges.
            const auto invariant = loop_invariant(flow, node, scan);
            auto edges = condition(node.operands.front(), invariant, scan);
            if (edges.yes.reachable) {
                region(node.body, edges.yes, scan);
                Flow latch = invariant;
                region(node.alternative, latch, scan);
            }
            flow.non_nil = invariant.non_nil;
            flow.tags = invariant.tags;
            return false;
        }
        case IrOp::Cleanup:
            scan.all_returns_proved = false;
            return false;
        default:
            break;
        }

        if (!node.body.empty() || !node.alternative.empty()) {
            // An unfamiliar region may exit or resume the enclosing body.
            scan.all_returns_proved = false;
            flow.forget();
            return false;
        }

        bool value = false;
        for (std::size_t i = 0; i < node.operands.size() && flow.reachable; ++i) {
            const auto& operand = node.operands[i];
            if (node.op == IrOp::Store && i == 0 && frame_load(operand, scan) != no_symbol) continue;
            value = visit(operand, flow, scan);
        }
        if (!flow.reachable) return false;

        switch (node.op) {
        case IrOp::Initialize:
        case IrOp::Store: {
            const auto binding = node.op == IrOp::Initialize ? node.symbol : frame_load(node.operands.front(), scan);
            if (!frame_slot(binding, scan)) {
                flow.forget();
                return false;
            }
            if (value && class_reference(program_.symbols[binding].type)) {
                flow.non_nil.insert(binding);
            } else {
                flow.non_nil.erase(binding);
            }
            written(flow, binding, node.operands.empty() ? nullptr : &node.operands.back(), scan);
            return false;
        }
        case IrOp::Return:
            scan.saw_return = true;
            scan.all_returns_proved &= value;
            flow.reachable = false;
            return false;
        case IrOp::Break:
        case IrOp::Continue:
        case IrOp::TrapMessage:
        case IrOp::Fail:
            flow.reachable = false;
            return false;
        case IrOp::Load:
            return flow.non_nil.contains(reference_load(node, scan));
        // A call or an allocation writes no slot of this frame: in executable
        // IR only this function's Initialize and Store do (a reference to a
        // local is shared storage by now, reference_storage.hpp), and the
        // flow follows those, the ones in the call's operands included.
        case IrOp::Allocate:
            return class_reference(node.type);
        case IrOp::Call:
        case IrOp::VirtualCall:
            return class_reference(node.type) && proved_result(target(node));
        case IrOp::Field:
        case IrOp::Index:
        case IrOp::Project:
        case IrOp::EnumProject:
        case IrOp::Integer:
        case IrOp::Float:
        case IrOp::String:
        case IrOp::Boolean:
        case IrOp::Nil:
        case IrOp::Unary:
        case IrOp::Binary:
        case IrOp::ClassIs:
        case IrOp::ClassCast:
        case IrOp::Convert:
        case IrOp::Reference:
        case IrOp::Receiver:
        case IrOp::Discard:
            // These may inspect a value or trap, but cannot write to a slot.
            return false;
        case IrOp::Yield:
            scan.all_returns_proved = false;
            flow.forget();
            return false;
        default:
            // This includes globals by indirection, field
            // mutation, destruction, scheduler operations and unknown calls.
            flow.forget();
            return false;
        }
    }
};

} // namespace

NilProof::NilProof(const IrProgram& program) {
    Analysis analysis(program, proved_, redundant_);
    for (const auto& body : program.bodies) analysis.run(body);
}

} // namespace neura::optimization
