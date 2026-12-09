#include "escape_walk.hpp"

#include "class_hooks.hpp"
#include "pointer_safety.hpp"

#include <algorithm>
#include <utility>

namespace neura {

EscapeWalker::EscapeWalker(const IrProgram& program, const PurityAnalysis& purity, Report report, EscapePolicy policy,
                           Captured captured)
    : program_(program), purity_(purity), dispatch_(program), report_to_(std::move(report)), policy_(policy),
      captured_(std::move(captured)) {
    for (SymbolId id = 0; id < program.symbols.size(); ++id)
        if (program.symbols[id].kind == SymbolKind::Function && program.symbols[id].name == "$invoke")
            invokes_.emplace(program.symbols[id].owner, id);
}

void EscapeWalker::walk(const std::vector<IrNode>& region, std::size_t first, const std::set<SymbolId>& scoped) {
    scoped_ = scoped;
    inner_ = scoped;
    task_scopes_ = 0;
    report_ = false;
    for (std::size_t before = 0; before != scoped_.size();) {
        before = scoped_.size();
        for (auto i = first; i < region.size(); ++i) statement(region[i]);
    }
    report_ = true;
    for (auto i = first; i < region.size(); ++i) statement(region[i]);
}

bool EscapeWalker::keeps_receiver(const IrNode& call) const {
    // As in call(): a virtual call's receiver is slot 0, a direct call's
    // first operand slot 1.
    const auto kind = call.op == IrOp::VirtualCall ? retention(call, 0, true) : retention(call, 1, false);
    return kind == Retention::Elsewhere || kind == Retention::Unknown;
}

bool EscapeWalker::local(SymbolId id) const {
    return id < program_.symbols.size() &&
           (symbol(id).kind == SymbolKind::Local || symbol(id).kind == SymbolKind::Parameter);
}

// Whether a value of `type` can hold a reference to the value.
bool EscapeWalker::can_hold(const IrType& type) {
    switch (type.kind) {
    case TypeKind::Void:
    case TypeKind::Bool:
    case TypeKind::Integer:
    case TypeKind::Char:
    case TypeKind::Float:
    case TypeKind::String:
    case TypeKind::Module:
        return false;
    default:
        return true;
    }
}

bool EscapeWalker::holds(const IrType& type) const {
    return can_hold(type) && !(policy_.immutable_leaves && immutable_type(program_, type));
}

// Whether a function the call may run has a result its summary does not
// describe.
bool EscapeWalker::result_unknown(const IrNode& call, bool dispatched) const {
    for (const auto target : dispatched ? dispatch_.of(call) : std::vector<SymbolId>{call.symbol}) {
        if (target >= program_.symbols.size()) return true;
        if (dispatched && !symbol(target).has_body && !symbol(target).external) continue;
        const auto* summary = purity_.summary(target);
        if (!summary || summary->result.unknown) return true;
    }
    return false;
}

// Whether the body of the closure class `cls` keeps what the closure
// captured: its receiver.
bool EscapeWalker::kept_by_closure(SymbolId cls) const {
    const auto invoke = invokes_.find(cls);
    if (invoke == invokes_.end()) return false;
    IrNode call;
    call.symbol = invoke->second;
    const auto kind = retention(call, 0, false);
    return kind == Retention::Elsewhere || kind == Retention::Unknown;
}

void EscapeWalker::capture(const IrNode& literal, SymbolId cls) const {
    if (!report_ || !captured_) return;
    const auto invoke = invokes_.find(cls);
    captured_(literal, invoke == invokes_.end() ? no_symbol : invoke->second);
}

// Whether a closure literal's body returns what it captured.
bool EscapeWalker::returns_capture(const IrNode& literal) const {
    if ((literal.op != IrOp::Allocate && literal.op != IrOp::MakeClosure) || literal.symbol >= program_.symbols.size())
        return false;
    const auto invoke = invokes_.find(symbol(literal.symbol).owner);
    if (invoke == invokes_.end() || !holds(symbol(invoke->second).type)) return false;
    IrNode call;
    call.symbol = invoke->second;
    return retention(call, 0, false) == Retention::ByResult;
}

// A set clause that an admission runs receives the destination's old value,
// which holds the value, as `instance` (its second parameter): the clause
// must not keep it.
void EscapeWalker::overwritten(const IrNode& admit) {
    if (!hooks_) hooks_.emplace(program_);
    for (const auto clause : hooks_->targets(admit)) {
        IrNode call;
        call.symbol = clause;
        const auto kind = retention(call, 2, false);
        if (kind == Retention::Elsewhere || kind == Retention::Unknown) {
            const auto owner = hook_owner(symbol(clause));
            escape(Escape::Retained, admit.span,
                   "the set clause of " + (owner < program_.symbols.size() ? symbol(owner).name : std::string("?")));
        }
    }
}

void EscapeWalker::escape(Escape kind, const Span& at, const std::string& callee) const {
    if (!report_) return;
    report_to_(kind, at, callee);
}

void EscapeWalker::statements(const std::vector<IrNode>& region) {
    for (const auto& item : region) statement(item);
}

void EscapeWalker::statement(const IrNode& node) {
    switch (node.op) {
    case IrOp::Initialize: {
        if (node.operands.empty()) {
            inner_.insert(node.symbol);
            return;
        }
        const bool held = expression(node.operands.front());
        if (!local(node.symbol)) {
            if (held) escape(Escape::StoredOutside, node.operands.front().span);
            return;
        }
        inner_.insert(node.symbol);
        if (held) scoped_.insert(node.symbol);
        return;
    }
    case IrOp::Store: {
        const auto& destination = node.operands.front();
        for (const auto& part : destination.operands) expression(part);
        // A store of an admitted value runs the set clause with what the
        // destination held as `instance`.
        if (destination.op != IrOp::Pending && node.operands.back().op == IrOp::HookAdmit && expression(destination))
            overwritten(node.operands.back());
        const bool held = expression(node.operands.back());
        if (!held) return;
        if (destination.op == IrOp::Pending) {
            escape(Escape::Returned, node.operands.back().span);
            return;
        }
        if (destination.op == IrOp::Load && local(destination.symbol)) {
            if (!inner_.contains(destination.symbol)) escape(Escape::OuterBinding, node.operands.back().span);
            scoped_.insert(destination.symbol);
            return;
        }
        escape(destination.op == IrOp::Field   ? Escape::Field
               : destination.op == IrOp::Index ? Escape::Element
                                               : Escape::Global,
               node.operands.back().span);
        return;
    }
    case IrOp::Return:
        if (!node.operands.empty() && expression(node.operands.front()))
            escape(Escape::Returned, node.operands.front().span);
        return;
    case IrOp::TaskScope:
        if (node.symbol != no_symbol) inner_.insert(node.symbol);
        ++task_scopes_;
        statements(node.body);
        --task_scopes_;
        return;
    // Control flow: its condition is only tested, and its regions are
    // statements of the region.
    case IrOp::Block:
    case IrOp::Branch:
    case IrOp::Loop:
    case IrOp::Cleanup:
        for (const auto& operand : node.operands) expression(operand);
        statements(node.body);
        statements(node.alternative);
        return;
    // Anything else is an expression whose value the statement drops, which
    // the expression walk checks, an unlisted operation included.
    default:
        expression(node);
        return;
    }
}

// The worst retention of `slot` over the functions the call may run. A
// declaration without code (an interface's or abstract method) runs nothing
// itself; a call with no code to run at all is unknown.
EscapeWalker::Retention EscapeWalker::retention(const IrNode& call, std::size_t slot, bool dispatched) const {
    const auto callee = call.symbol;
    auto worst = Retention::NotRetained;
    bool code = false;
    for (const auto target : dispatched ? dispatch_.of(call) : std::vector<SymbolId>{callee}) {
        if (target >= program_.symbols.size()) return Retention::Unknown;
        const auto& item = symbol(target);
        if (dispatched && !item.has_body && !item.external) continue;
        code = true;
        const auto* summary = purity_.summary(target);
        if (!summary || slot >= summary->retention.size()) return Retention::Unknown;
        worst = std::max(worst, summary->retention[slot]);
    }
    return code ? worst : Retention::Unknown;
}

// At an allocation, the constructor's receiver (slot 0) is the new object,
// which is the result: a parameter that only becomes reachable from it is
// retained by the result.
EscapeWalker::Retention EscapeWalker::constructed(SymbolId init, std::size_t slot) const {
    IrNode call;
    call.symbol = init;
    const auto kind = retention(call, slot, false);
    if (kind != Retention::Elsewhere) return kind;
    const auto* summary = purity_.summary(init);
    const auto has = [&](const PurityAnalysis::Roots& roots) {
        return roots.fresh || roots.unknown || roots.slots.contains(slot) || roots.inside.contains(slot);
    };
    if (has(summary->escapes) || has(summary->leaks)) return kind;
    for (const auto& [from, linked] : summary->links)
        if (from != 0 && has(linked)) return kind;
    return Retention::ByResult;
}

// A call: each argument that may hold the value is checked against its
// slot's retention. The result holds it when a slot is retained by the
// result.
bool EscapeWalker::call(const IrNode& node, std::size_t first_slot, bool dispatched) {
    // `object.field = x` through a setter adapter admits `x` to the field,
    // whose stored reference is the set clause's `instance`.
    if (node.operands.size() >= 2 && node.operands.back().op == IrOp::HookAdmit &&
        node.operands.back().symbol < program_.symbols.size() && expression(node.operands.front()) &&
        holds(symbol(node.operands.back().symbol).type))
        overwritten(node.operands.back());
    bool result = false;
    bool given = false;
    for (std::size_t i = 0; i < node.operands.size(); ++i) {
        const auto& operand = node.operands[i];
        if (!expression(operand)) continue;
        given = true;
        if (policy_.closure_results_escape && returns_capture(operand)) {
            // Only with_read's callback: it returns what the callback
            // returns, and keeps nothing.
            if (i == 1 && node.symbol < program_.symbols.size() && trusted_pointer_declaration(program_, node.symbol) &&
                symbol(node.symbol).name.starts_with("with_read")) {
                result = true;
                continue;
            }
            const auto& callee = node.symbol < program_.symbols.size() ? symbol(node.symbol).name : std::string("?");
            escape(Escape::ReturnedToCallee, operand.span, callee);
        }
        const auto kind = node.op == IrOp::Allocate ? constructed(node.symbol, first_slot + i)
                                                    : retention(node, first_slot + i, dispatched);
        if (kind == Retention::NotRetained) continue;
        if (kind == Retention::ByResult) {
            result = true;
            continue;
        }
        const auto& callee = node.symbol < program_.symbols.size() ? symbol(node.symbol).name : std::string("?");
        if (callee == "send" || callee == "try_send") escape(Escape::Sent, operand.span);
        if (operand.op == IrOp::MakeClosure) escape(Escape::CapturedRetained, operand.span, callee);
        // After specialization a call of a function value is a call of its
        // signature's `$invoke`.
        if (dispatched && i > 0 && callee == "$invoke" && symbol(node.symbol).owner < program_.symbols.size() &&
            symbol(symbol(node.symbol).owner).name.starts_with("$signature"))
            escape(Escape::FunctionValue, operand.span);
        escape(Escape::Retained, operand.span, callee);
    }
    if (given && policy_.unknown_results_hold && node.op != IrOp::Allocate && result_unknown(node, dispatched))
        result = true;
    return result && (!policy_.immutable_leaves || holds(node.type));
}

// Whether the value of `node` may be the value or hold it.
bool EscapeWalker::expression(const IrNode& node) {
    switch (node.op) {
    case IrOp::Load:
        for (const auto& qualifier : node.operands) expression(qualifier);
        return local(node.symbol) && scoped_.contains(node.symbol) &&
               (!policy_.immutable_leaves || holds(symbol(node.symbol).type));
    case IrOp::Call:
    case IrOp::ExternalCall:
        return call(node, 1, false);
    case IrOp::Allocate: {
        const bool held = call(node, 1, false);
        // After specialization a closure literal is an allocation of its
        // closure class, whose constructor takes the captures.
        if (held && node.symbol < program_.symbols.size()) {
            const auto cls = symbol(node.symbol).owner;
            if (cls < program_.symbols.size() && symbol(cls).name.starts_with("$closure")) {
                if (kept_by_closure(cls)) escape(Escape::KeptByClosure, node.span);
                capture(node, cls);
            }
        }
        return held;
    }
    // A hook event yields the value it observes or admits.
    case IrOp::HookRead:
    case IrOp::HookAdmit: {
        bool held = false;
        for (const auto& operand : node.operands) held = expression(operand) || held;
        if (!held) return false;
        // The event runs the clauses that apply to its type, with the value
        // as `instance` or `value`: each clause's summary must not keep it.
        if (!hooks_) hooks_.emplace(program_);
        for (const auto clause : hooks_->targets(node)) {
            IrNode call;
            call.symbol = clause;
            const auto slots = clause < program_.symbols.size() ? symbol(clause).parameters.size() + 1 : 1;
            for (std::size_t slot = 1; slot < slots; ++slot) {
                const auto kind = retention(call, slot, false);
                if (kind == Retention::Elsewhere || kind == Retention::Unknown) {
                    const auto owner = hook_owner(symbol(clause));
                    escape(Escape::Retained, node.span,
                           std::string(node.op == IrOp::HookRead ? "the get clause" : "the set clause") + " of " +
                               (owner < program_.symbols.size() ? symbol(owner).name : std::string("?")));
                }
            }
        }
        return held;
    }
    case IrOp::VirtualCall:
        return call(node, 0, true);
    case IrOp::CallClosure: {
        for (std::size_t i = 1; i < node.operands.size(); ++i)
            if (expression(node.operands[i])) escape(Escape::FunctionValue, node.operands[i].span);
        // A function value that captured the value may return it.
        const bool held = !node.operands.empty() && expression(node.operands.front());
        return held && holds(node.type);
    }
    // A part of a value that holds the value may be the value.
    case IrOp::Field:
    case IrOp::Index:
    case IrOp::Project:
    case IrOp::EnumProject:
    case IrOp::AnyUnpack: {
        bool held = false;
        for (const auto& operand : node.operands) held = expression(operand) || held;
        return held && holds(node.type);
    }
    case IrOp::Spawn: {
        // Without joined tasks, a task's captures are checked before what
        // its body does with them.
        if (!policy_.joined_tasks && !node.operands.empty() &&
            (node.operands.front().op == IrOp::Allocate || node.operands.front().op == IrOp::MakeClosure)) {
            bool captured = false;
            for (const auto& operand : node.operands.front().operands) captured = expression(operand) || captured;
            if (captured) escape(Escape::Task, node.span);
        }
        const bool held = !node.operands.empty() && expression(node.operands.front());
        if (held && (task_scopes_ == 0 || !policy_.joined_tasks)) escape(Escape::Task, node.span);
        return false;
    }
    case IrOp::Append: {
        bool held = false;
        for (std::size_t i = 0; i < node.operands.size(); ++i) {
            const bool value = expression(node.operands[i]);
            if (i > 0) held = held || value;
        }
        if (held) escape(Escape::List, node.operands.back().span);
        return false;
    }
    case IrOp::ScopedValue:
    case IrOp::SelectValue: {
        for (const auto& operand : node.operands) expression(operand);
        bool held = false;
        for (const auto* region : {&node.body, &node.alternative}) {
            for (std::size_t i = 0; i < region->size(); ++i) {
                if (i + 1 == region->size() && (*region)[i].type.kind != TypeKind::Void) {
                    held = expression((*region)[i]) || held;
                } else {
                    statement((*region)[i]);
                }
            }
        }
        return held;
    }
    case IrOp::MakeClosure: {
        // A function value that captured the value holds it, and its body
        // must not keep it: its receiver is what it captured.
        bool held = false;
        for (const auto& operand : node.operands) held = expression(operand) || held;
        if (!held || node.symbol >= program_.symbols.size()) return held;
        if (kept_by_closure(program_.symbols[node.symbol].owner)) escape(Escape::KeptByClosure, node.span);
        capture(node, program_.symbols[node.symbol].owner);
        return held;
    }
    case IrOp::EnumConstruct:
    case IrOp::Tuple:
    case IrOp::Collection:
    case IrOp::RepeatCollection:
    case IrOp::AnyPack:
    case IrOp::ClassCast: {
        bool held = false;
        for (const auto& operand : node.operands) held = expression(operand) || held;
        return held;
    }
    // remove_at changes a list and keeps nothing; a result taken out of a
    // list that holds the value may be the value.
    case IrOp::RemoveAt: {
        bool held = false;
        for (std::size_t i = 0; i < node.operands.size(); ++i) {
            const bool value = expression(node.operands[i]);
            if (i == 0) held = value;
        }
        return held && holds(node.type);
    }
    // A value member runs the members of the objects inside the value, such
    // as a class's own to_string or equals, which may keep what they reach.
    case IrOp::ValueEquals:
    case IrOp::ValueHash:
    case IrOp::ValueText: {
        bool held = false;
        for (const auto& operand : node.operands) held = expression(operand) || held;
        if (!held || node.operands.empty()) return false;
        bool deferred = false;
        const auto members = dispatch_.value_members(node.operands.front().type, node.op, deferred);
        if (deferred) escape(Escape::Unlisted, node.span, std::string(ir_op_spelling(node.op)));
        for (const auto member : members) {
            IrNode call;
            call.symbol = member;
            const auto slots = member < program_.symbols.size() ? symbol(member).parameters.size() + 1 : 1;
            for (std::size_t slot = 0; slot < slots; ++slot) {
                const auto kind = retention(call, slot, false);
                if (kind != Retention::NotRetained && kind != Retention::ByResult)
                    escape(Escape::Retained, node.span, member < program_.symbols.size() ? symbol(member).name : "?");
            }
        }
        // A string, a bool or a hash.
        return false;
    }
    // A scheduler operation: a transfer check yields its operand; a send,
    // also a select's send arm, is an escape; any other is not listed.
    case IrOp::SchedulerCall: {
        bool held = false;
        for (const auto& operand : node.operands) held = expression(operand) || held;
        if (!held) return false;
        if (node.text == "transfer.check") return holds(node.type);
        if (node.text == "channel.send" || node.text == "channel.try_send" || node.text.starts_with("select"))
            escape(Escape::Sent, node.span);
        escape(Escape::Unlisted, node.span, node.text);
        return false;
    }
    // Listed as safe: each reads a number, a tag, a type or an identity from
    // its operands, or builds a string, and keeps none of them.
    case IrOp::Length:
    case IrOp::CollectionVersion:
    case IrOp::TextLength:
    case IrOp::TextByteAt:
    case IrOp::TextEqual:
    case IrOp::EnumTag:
    case IrOp::AnyTag:
    case IrOp::ClassIs:
    case IrOp::TypeOf:
    case IrOp::ClassHash:
    case IrOp::ClassText:
    case IrOp::TextSlice:
    case IrOp::TextFromUtf8:
    case IrOp::ConcatText:
    // Listed as safe: each ends the run with its message.
    case IrOp::Fail:
    case IrOp::TrapMessage:
    // Listed as safe: each tests its operands and yields a bool.
    case IrOp::ShortCircuit:
    case IrOp::ComparisonChain:
        for (const auto& operand : node.operands) expression(operand);
        for (const auto& item : node.body) expression(item);
        return false;
    // Listed as safe: each computes a value from its operands and keeps
    // none of them; a result that is an object is one of its operands.
    case IrOp::Unary:
    case IrOp::Binary:
    case IrOp::Convert:
    case IrOp::ReinterpretFloat: {
        bool held = false;
        for (const auto& operand : node.operands) held = expression(operand) || held;
        return held && holds(node.type);
    }
    // A reference to a place holds what contains the place: the local's
    // value, or the object whose field or element it is, whatever the
    // place's own type.
    case IrOp::ReferencePlace: {
        bool held = false;
        for (const auto& operand : node.operands) held = expression(operand) || held;
        const IrNode* place = node.operands.empty() ? nullptr : &node.operands.front();
        while (place && place->op == IrOp::ScopedValue && !place->body.empty()) place = &place->body.back();
        if (!place) return held;
        if (place->op == IrOp::Load) return held || (local(place->symbol) && scoped_.contains(place->symbol));
        if ((place->op == IrOp::Field || place->op == IrOp::Index) && !place->operands.empty())
            return expression(place->operands.front()) || held;
        // Any other place: default-deny.
        if (held) escape(Escape::Unlisted, node.span, std::string(ir_op_spelling(node.op)));
        return false;
    }
    // Drops the value of its operand.
    case IrOp::Discard:
    // Leave the region's current iteration, which keeps nothing.
    case IrOp::Break:
    case IrOp::Continue:
    // Constants, and the receiver, which the walk does not track.
    case IrOp::Integer:
    case IrOp::Float:
    case IrOp::String:
    case IrOp::Boolean:
    case IrOp::Nil:
    case IrOp::Reference:
    case IrOp::Receiver:
        for (const auto& operand : node.operands) expression(operand);
        return false;
    default: {
        // Default-deny: an operation the walk does not list may keep its
        // operands.
        bool held = false;
        for (const auto& operand : node.operands) held = expression(operand) || held;
        for (const auto& item : node.body) held = expression(item) || held;
        for (const auto& item : node.alternative) held = expression(item) || held;
        if (held) escape(Escape::Unlisted, node.span, std::string(ir_op_spelling(node.op)));
        return false;
    }
    }
}

} // namespace neura
