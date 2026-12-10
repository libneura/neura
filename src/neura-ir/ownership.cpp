#include "ownership.hpp"
#include "optional_layout.hpp"

#include "escape_walk.hpp"
#include "pointer_safety.hpp"
#include "purity.hpp"
#include "util/diagnostic.hpp"

#include <algorithm>
#include <map>
#include <functional>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace neura {
namespace {

enum class Own : std::uint8_t { Owned, Moved, MaybeMoved };

struct Fact {
    Own state = Own::Owned;
    Span moved{};
    // Set when a closure captured the owner.
    bool captured = false;
};

// The owner places at one point of a body. A place with no fact is owned.
// `live` is false after a statement that never completes.
struct State {
    std::map<SymbolId, Fact> facts;
    // Owners that a deferred with_read or with_mut borrows until the end of
    // the block of its `defer`, with the span of the `defer`.
    std::map<SymbolId, Span> pins;
    bool live = true;
};

Own state_of(const State& in, SymbolId id) {
    const auto found = in.facts.find(id);
    return found == in.facts.end() ? Own::Owned : found->second.state;
}

// The state after either of two paths: a place that moved on one of them,
// or may have, may have moved.
State merge(const State& first, const State& second) {
    if (!first.live) return second;
    if (!second.live) return first;
    State merged;
    const auto add = [&](SymbolId id, const Fact& fact) {
        if (merged.facts.contains(id)) return;
        const auto a = state_of(first, id);
        const auto b = state_of(second, id);
        merged.facts[id] = {a == b ? a : Own::MaybeMoved, fact.moved, fact.captured};
    };
    for (const auto& [id, fact] : first.facts) add(id, fact);
    for (const auto& [id, fact] : second.facts) add(id, fact);
    // A pin on either path holds after the merge.
    merged.pins = first.pins;
    merged.pins.insert(second.pins.begin(), second.pins.end());
    return merged;
}

bool same(const State& first, const State& second) {
    if (first.live != second.live) return false;
    if (!first.live) return true;
    for (const auto& [id, fact] : first.facts)
        if (state_of(second, id) != fact.state) return false;
    for (const auto& [id, fact] : second.facts)
        if (state_of(first, id) != fact.state) return false;
    if (first.pins.size() != second.pins.size()) return false;
    for (const auto& [id, span] : first.pins)
        if (!second.pins.contains(id)) return false;
    return true;
}

// How the value of a node is used by its parent.
enum class Use : std::uint8_t {
    // As a value: an owner moves.
    Value,
    // As the receiver of a method of UniquePointer other than move().
    Borrow,
    // As the receiver of move(): an owner moves, and a place the compiler
    // cannot follow may be taken.
    Take,
    // Compared with `==` or `!=`, or tested for nil.
    Compare,
};

// A with_read or with_mut call of an owner, with the closure literal it runs
// and the method.
struct BorrowCall {
    const IrNode* call;
    const IrNode* literal;
    const IrSymbol* method;
};

class Checker {
public:
    Checker(const IrProgram& program, const InstantiationOrigins* origins) : program_(program), origins_(origins) {}

    void check() {
        placement();
        unchecked_callbacks();
        borrowing_callbacks();
        for (const auto& body : program_.bodies) {
            if (body.owner >= program_.symbols.size() || trusted_pointer_declaration(program_, body.owner)) continue;
            if (!mentions_owner(body.instructions)) continue;
            State state;
            loops_.clear();
            try {
                statements(body.instructions, state);
            } catch (Diagnostic& error) {
                // In a generic's instance: at the program's call too.
                if (origins_) origins_->label(error, program_, body.owner);
                throw;
            }
        }
        lent_targets();
    }

private:
    // A closure literal: an allocation of a closure class (after
    // specialization) or a MakeClosure (before it). Its operands are the
    // captures, in the order of the closure class's constructor.
    SymbolId closure_class(const IrNode& node) const {
        if ((node.op != IrOp::Allocate && node.op != IrOp::MakeClosure) || node.symbol >= program_.symbols.size())
            return no_symbol;
        const auto owner = program_.symbols[node.symbol].owner;
        if (owner >= program_.symbols.size() || program_.symbols[owner].kind != SymbolKind::Class ||
            !program_.symbols[owner].name.starts_with("$closure"))
            return no_symbol;
        return owner;
    }

    // The capture field that each constructor argument of a closure literal
    // initializes, read from the constructor's body (`$captureN = parameter`).
    // Empty when the body does not have that form.
    std::map<std::size_t, SymbolId> capture_fields(const IrNode& literal) const {
        std::map<std::size_t, SymbolId> fields;
        if (literal.symbol >= program_.symbols.size()) return fields;
        const auto& init = program_.symbols[literal.symbol];
        const IrBody* body = nullptr;
        for (const auto& candidate : program_.bodies)
            if (candidate.owner == literal.symbol) body = &candidate;
        if (!body) return fields;
        for (const auto& node : body->instructions) {
            if (node.op != IrOp::Store || node.operands.size() != 2) continue;
            const auto& destination = node.operands.front();
            const auto& value = node.operands.back();
            if (destination.op != IrOp::Field || value.op != IrOp::Load) continue;
            for (std::size_t i = 0; i < init.parameters.size(); ++i)
                if (init.parameters[i] == value.symbol) fields[i] = destination.symbol;
        }
        return fields;
    }

    // with_read<U> is specialized once per U, so its name carries the
    // argument.
    static bool borrow_method(const IrSymbol& method) {
        return method.name == "with_mut" || method.name == "with_read" || method.name.starts_with("with_read<");
    }

    // The callback of a call of with_read or with_mut on an owner, when it is
    // a closure literal; nullptr otherwise.
    const IrNode* borrowing_literal(const IrNode& call) const {
        const auto* method = owner_method(call);
        if (!method || !borrow_method(*method) || call.operands.size() != 2) return nullptr;
        const auto& callback = call.operands.back();
        return closure_class(callback) == no_symbol ? nullptr : &callback;
    }

    // E0464: the callback of with_read or with_mut is checked where it is
    // written (E0462, E0467), so it is a lambda or a named function at the
    // call: a closure literal there. A function value passed in or kept in
    // a binding is not, and neither is the parameter of the function value
    // that `owner.with_mut` would make.
    void unchecked_callbacks() {
        for (const auto& body : program_.bodies) {
            if (body.owner >= program_.symbols.size() || trusted_pointer_declaration(program_, body.owner)) continue;
            const auto deferred = deferred_literals(body.instructions);
            const std::function<void(const std::vector<IrNode>&)> scan = [&](const std::vector<IrNode>& nodes) {
                for (const auto& node : nodes) {
                    const auto* method = owner_method(node);
                    if (method && borrow_method(*method) && node.operands.size() == 2) {
                        const auto* literal = callback_literal(node.operands.back(), deferred);
                        if (!literal) unchecked(node, *method);
                        borrows_.push_back({&node, literal, method});
                    }
                    scan(node.operands);
                    scan(node.body);
                    scan(node.alternative);
                }
            };
            scan(body.instructions);
        }
    }

    // The `$invoke` of a closure literal's class, or nothing.
    SymbolId invoke_of(const IrNode& literal) const {
        const auto cls = closure_class(literal);
        for (SymbolId id = 0; id < program_.symbols.size(); ++id)
            if (program_.symbols[id].owner == cls && program_.symbols[id].kind == SymbolKind::Function &&
                program_.symbols[id].name == "$invoke")
                return id;
        return no_symbol;
    }

    // E0462: the target an owner lends to a with_read or with_mut callback
    // is the callback's parameter, and may not outlive the call. The escape
    // walk of a `using` resource (E0475) checks it over the callback's body,
    // except that a value of a deeply immutable type may leave, a task may
    // not capture it at all, and a call that returns what it cannot describe
    // (such as the result of a nested with_read) may return it, and a
    // function value that returns the target is given only to a borrow
    // method of the pointer library, which returns what it returns. A named
    // function given as the callback is called by the closure that names
    // it, so its summary decides.
    void lent_targets() const {
        if (std::ranges::none_of(borrows_, [](const BorrowCall& borrow) { return borrow.literal != nullptr; })) return;
        std::map<SymbolId, const IrBody*> bodies;
        for (const auto& body : program_.bodies) bodies[body.owner] = &body;
        const PurityAnalysis purity(program_);
        EscapePolicy policy;
        policy.joined_tasks = false;
        policy.immutable_leaves = true;
        policy.unknown_results_hold = true;
        policy.closure_results_escape = true;
        const BorrowCall* current = nullptr;
        SymbolId target = no_symbol;
        const EscapeWalker::Report report = [&](Escape kind, const Span& at, const std::string& callee) {
            lent(kind, at, callee, *current, target);
        };
        // E0467: a function value made in a with_read callback that captures
        // the target may not write what it captured.
        const EscapeWalker::Captured captured = [&](const IrNode& literal, SymbolId invoke) {
            if (!reading(*current)) return;
            const auto* summary = invoke == no_symbol ? nullptr : purity.summary(invoke);
            if (!summary || summary->writes.contains(0))
                changed(literal.span, "captured here by a function value that may change it", *current, target);
        };
        EscapeWalker walker(program_, purity, report, policy, captured);
        for (const auto& borrow : borrows_) {
            if (!borrow.literal) continue;
            const auto invoke = invoke_of(*borrow.literal);
            const auto body = bodies.find(invoke);
            // Fail closed: a callback whose body is not here is not checked.
            if (invoke == no_symbol || body == bodies.end() || program_.symbols[invoke].parameters.empty())
                throw Diagnostic(borrow.literal->span, "the compiler cannot find the body of this callback, so it "
                                                       "cannot check it")
                    .with_code("E0464")
                    .label("a with_read or with_mut callback is checked where it is written")
                    .help("pass a lambda or the name of a function with a body");
            current = &borrow;
            target = program_.symbols[invoke].parameters.front();
            walker.walk(body->second->instructions, 0, {target});
            if (reading(borrow)) read_only(purity, invoke, borrow, target);
        }
    }

    static bool reading(const BorrowCall& borrow) { return borrow.method->name != "with_mut"; }

    // E0467 (spec 2.4 rule 5): a with_read callback does not write its
    // target, or an object reached from it, by its summary's write facts
    // (purity.hpp), which follow aliases and calls. A callback with no
    // summary counts as writing. A target handed to code the summary cannot
    // see is not written there but leaked, which E0462 rejects.
    void read_only(const PurityAnalysis& purity, SymbolId invoke, const BorrowCall& borrow, SymbolId target) const {
        const auto* summary = purity.summary(invoke);
        if (!summary) changed(borrow.literal->span, "the compiler cannot see what this callback does", borrow, target);
        const auto write = summary->writes.find(1);
        if (write == summary->writes.end()) return;
        // The write itself, at the end of the chain of calls that reaches it.
        auto reason = write->second;
        std::vector<std::string> through;
        for (std::set<SymbolId> seen; reason.callee != no_symbol && reason.slot && seen.insert(reason.callee).second;) {
            const auto* callee = purity.summary(reason.callee);
            if (!callee) break;
            const auto next = callee->writes.find(*reason.slot);
            if (next == callee->writes.end()) break;
            through.push_back(program_.symbols[reason.callee].name);
            reason = next->second;
        }
        auto first = write->second.span;
        // A named function's closure calls it at the name, which the
        // callback's own span already shows.
        if (through.empty() || first.offset != borrow.literal->span.offset) {
            changed(first, through.empty()             ? std::string("changed here")
                           : through.front() == "$invoke" ? std::string("changed by the callback this call runs")
                           : through.front() == "$class_set" ? std::string("changed by the set clause this store runs")
                           : through.front() == "$class_get" ? std::string("changed by the get clause this read runs")
                                                          : "changed by the call of '" + through.front() + "' here",
                    borrow, target, through.empty() ? std::optional<Span>{} : std::optional<Span>{reason.span});
        }
        changed(reason.span, "changed here, by '" + through.front() + "'", borrow, target);
    }

    [[noreturn]] void changed(const Span& at, const std::string& what, const BorrowCall& borrow, SymbolId target,
                              std::optional<Span> write = {}) const {
        const auto& item = program_.symbols[target].name;
        auto error = Diagnostic(at, "'" + item + "' is lent to this with_read callback, which cannot change it")
            .with_code("E0467")
            .label(what);
        if (write) error.label(*write, "this write changes it");
        error.label(borrow.call->operands.front().span, "this owner lends its target for reading");
        error.note("with_read lends the target for reading only, and other with_read calls of the same owner may "
                   "read it at the same time")
            .help("use with_mut to change the target");
        throw error;
    }

    [[noreturn]] void lent(Escape kind, const Span& at, const std::string& callee, const BorrowCall& borrow,
                           SymbolId target) const {
        const auto name = borrow.method->name.starts_with("with_read") ? std::string("with_read") : borrow.method->name;
        std::string how;
        switch (kind) {
        case Escape::StoredOutside: how = "stored outside the callback"; break;
        case Escape::Returned: how = "returned"; break;
        case Escape::OuterBinding: how = "stored in a binding outside the callback"; break;
        case Escape::Field: how = "stored in a field"; break;
        case Escape::Element: how = "stored in an element"; break;
        case Escape::Global: how = "stored in a global"; break;
        case Escape::List: how = "stored in a list"; break;
        case Escape::Sent: how = "sent on a channel"; break;
        case Escape::CapturedRetained: how = "captured by a function value that '" + callee + "' retains"; break;
        case Escape::Retained: how = "retained by '" + callee + "'"; break;
        case Escape::FunctionValue: how = "passed to a function value, which may retain it"; break;
        case Escape::KeptByClosure: how = "captured by a function value whose body keeps it"; break;
        case Escape::Task: how = "captured by a task"; break;
        case Escape::ReturnedToCallee: how = "captured by a function value that returns it to '" + callee + "'"; break;
        case Escape::Unlisted: how = "given to an operation the check does not follow ('" + callee + "')"; break;
        }
        const auto& item = program_.symbols[target].name;
        throw Diagnostic(at, "'" + item + "' is lent to this " + name + " callback and cannot be " + how)
            .with_code("E0462")
            .label(borrow.call->operands.front().span, "this owner lends its target to the callback until it returns")
            .note("the owner holds the only reference to its target; a reference kept after the callback could "
                  "reach the target while the owner moves it or lends it again")
            .help("keep a number, a string or a deeply immutable value read from it instead, or move the owner to "
                  "keep the target");
    }

    // `defer owner.with_read(callback)` hoists the callback into a `$defer`
    // local, initialized once, when the defer is registered.
    std::map<SymbolId, const IrNode*> deferred_literals(const std::vector<IrNode>& nodes) const {
        std::map<SymbolId, const IrNode*> literals;
        const std::function<void(const std::vector<IrNode>&)> scan = [&](const std::vector<IrNode>& items) {
            for (const auto& node : items) {
                if (node.op == IrOp::Initialize && node.operands.size() == 1 && node.symbol < program_.symbols.size() &&
                    program_.symbols[node.symbol].name.starts_with("$defer") &&
                    closure_class(node.operands.front()) != no_symbol)
                    literals[node.symbol] = &node.operands.front();
                scan(node.operands);
                scan(node.body);
                scan(node.alternative);
            }
        };
        scan(nodes);
        return literals;
    }

    // The closure literal a with_read or with_mut call runs: its callback
    // operand, or the literal a deferred call hoisted.
    const IrNode* callback_literal(const IrNode& callback, const std::map<SymbolId, const IrNode*>& deferred) const {
        if (closure_class(callback) != no_symbol) return &callback;
        if (callback.op != IrOp::Load) return nullptr;
        const auto found = deferred.find(callback.symbol);
        return found == deferred.end() ? nullptr : found->second;
    }

    [[noreturn]] void unchecked(const IrNode& call, const IrSymbol& method) const {
        const auto name = method.name.starts_with("with_read") ? std::string("with_read") : method.name;
        const auto& callback = call.operands.back();
        const std::string checked_where_written =
            "a with_read or with_mut callback is checked where it is written: it must not keep the target past "
            "the call, and a with_read callback must not change it";
        // A method taken as a function value calls it with the function
        // value's own parameter, at the span of the method's name.
        const bool bound = callback.span.offset == call.span.offset && callback.span.length == call.span.length;
        if (bound)
            throw Diagnostic(call.span, "UniquePointer's " + name + " cannot be taken as a function value")
                .with_code("E0464")
                .label("this would call " + name + " with a callback that is not written at a call")
                .note(checked_where_written)
                .help("call " + name + " here, with a lambda or a named function");
        throw Diagnostic(callback.span, "the callback of " + name + " is not written at the call")
            .with_code("E0464")
            .label("the compiler cannot check what this function value does with the target")
            .note(checked_where_written)
            .note("a function value passed in or kept in a binding is not checked there")
            .help("pass a lambda or the name of a function to " + name + " directly");
    }

    // Finds every callback literal given to with_read or with_mut, and the
    // capture fields through which it borrows another owner (a captured
    // local or parameter of an owner type). In such a callback, move() on
    // that field is E0463: the owner outside still owns its target.
    void borrowing_callbacks() {
        const std::function<void(const std::vector<IrNode>&)> scan = [&](const std::vector<IrNode>& nodes) {
            for (const auto& node : nodes) {
                if (const auto* literal = borrowing_literal(node)) {
                    const auto fields = capture_fields(*literal);
                    for (std::size_t i = 0; i < literal->operands.size(); ++i) {
                        const auto& capture = literal->operands[i];
                        if (capture.op != IrOp::Load || !tracked(capture.symbol)) continue;
                        const auto field = fields.find(i);
                        if (field != fields.end()) borrowed_fields_[field->second] = capture.symbol;
                    }
                }
                scan(node.operands);
                scan(node.body);
                scan(node.alternative);
            }
        };
        for (const auto& body : program_.bodies) scan(body.instructions);
    }

    bool owner_type(const IrType& type) const { return unique_owner_type(program_, type); }

    // E0466: an owner is not an element of an array or a list, a part of a
    // tuple, or an enum payload, where it could be copied with its container.
    // Type arguments are checked where they are instantiated (specialize.cpp).
    bool holds_owner(const IrType& type) const {
        if (owner_type(type)) return true;
        if (type.kind == TypeKind::Callable) return false;
        return std::ranges::any_of(type.arguments, [&](const IrType& part) { return holds_owner(part); });
    }

    bool contains_owner(const IrType& type) const {
        if (type.kind != TypeKind::Array && type.kind != TypeKind::List && type.kind != TypeKind::Tuple) return false;
        return std::ranges::any_of(type.arguments, [&](const IrType& part) { return holds_owner(part); });
    }

    static std::string shown(const IrType& type) {
        const auto part = [&](std::size_t i) { return i < type.arguments.size() ? shown(type.arguments[i]) : "?"; };
        switch (type.kind) {
        case TypeKind::Array:
            return part(0) + "[]";
        case TypeKind::List:
            return part(0) + "[list]";
        case TypeKind::Tuple: {
            std::string text = "(";
            for (std::size_t i = 0; i < type.arguments.size(); ++i) text += (i ? ", " : "") + shown(type.arguments[i]);
            return text + (type.arguments.size() == 1 ? ",)" : ")");
        }
        default:
            return type.name;
        }
    }

    [[noreturn]] void misplaced(const Span& span, const IrType& type, const std::string& what) const {
        throw Diagnostic(span, "a UniquePointer cannot be " + what)
            .with_code("E0466")
            .label("'" + shown(type) + "' would hold an owner the compiler cannot follow")
            .note("a container, a tuple or an enum value can be copied with what it holds; a UniquePointer is a "
                  "local, a parameter, a result, a field or a global, and nil stands for no owner")
            .help("keep each owner in a field of a class");
    }

    void placement() const {
        for (const auto& item : program_.symbols) {
            if (item.kind == SymbolKind::Variant) {
                // `UniquePointer<T>?` is the owner reference itself after
                // specialization (optional_layout.hpp), not an enum.
                if (const auto payload = library_optional_payload(program_, item.owner);
                    payload && owner_type(*payload))
                    continue;
                for (const auto& payload : item.payload_types)
                    if (holds_owner(payload)) misplaced(item.span, payload, "an enum payload");
                continue;
            }
            if (contains_owner(item.type)) misplaced(item.span, item.type, "an element of an array, a list or a tuple");
        }
        for (const auto& body : program_.bodies) {
            if (body.owner < program_.symbols.size() && trusted_pointer_declaration(program_, body.owner)) continue;
            nodes_placement(body.instructions);
        }
    }

    void nodes_placement(const std::vector<IrNode>& nodes) const {
        for (const auto& node : nodes) {
            if (contains_owner(node.type)) misplaced(node.span, node.type, "an element of an array, a list or a tuple");
            nodes_placement(node.operands);
            nodes_placement(node.body);
            nodes_placement(node.alternative);
        }
    }

    bool mentions_owner(const std::vector<IrNode>& nodes) const {
        for (const auto& node : nodes) {
            if (owner_type(node.type)) return true;
            if (mentions_owner(node.operands) || mentions_owner(node.body) || mentions_owner(node.alternative))
                return true;
        }
        return false;
    }

    bool tracked(SymbolId id) const {
        if (id >= program_.symbols.size()) return false;
        const auto& item = program_.symbols[id];
        return (item.kind == SymbolKind::Local || item.kind == SymbolKind::Parameter) && owner_type(item.type);
    }

    // The method a call runs on a UniquePointer receiver, or nothing.
    const IrSymbol* owner_method(const IrNode& call) const {
        if ((call.op != IrOp::VirtualCall && call.op != IrOp::Call) || call.operands.empty() ||
            !owner_type(call.operands.front().type) || call.symbol >= program_.symbols.size())
            return nullptr;
        const auto& method = program_.symbols[call.symbol];
        if (method.owner >= program_.symbols.size() ||
            pointer_class(program_, method.owner) != PointerKind::Unique)
            return nullptr;
        return &method;
    }

    [[noreturn]] void moved_use(const IrNode& use, const Fact& fact) const {
        const auto& name = program_.symbols[use.symbol].name;
        auto error = Diagnostic(use.span, "use of a moved UniquePointer '" + name + "'").with_code("E0460");
        // A move at or after the use in the source reached it through a
        // loop's back edge.
        const bool earlier_iteration = fact.moved.file == use.span.file && fact.moved.offset >= use.span.offset;
        if (earlier_iteration && fact.moved.offset == use.span.offset) {
            error.label("'" + name + "' moved here in an earlier iteration of the loop");
        } else if (fact.state == Own::MaybeMoved) {
            error.label("'" + name + "' may have moved before this use");
            error.label(fact.moved, earlier_iteration ? "moved here, in an earlier iteration of the loop"
                                                      : "moved here on some paths");
        } else {
            error.label("used here after it moved");
            error.label(fact.moved, earlier_iteration ? "moved here, in an earlier iteration of the loop"
                                    : fact.captured  ? "moved into the closure that captures it here"
                                                     : "moved here");
        }
        error.note("a UniquePointer has one owner at a time; a use as a value, such as an argument, a return or an "
                   "assignment, moves it, and so does move()");
        error.help("use the owner that move() returned, or give '" + name + "' a new owner before this use");
        throw error;
    }

    [[noreturn]] void borrowed_move(const IrNode& use, SymbolId owner) const {
        const auto& name = program_.symbols[owner].name;
        throw Diagnostic(use.span, "the owner '" + name + "' is borrowed by this callback and cannot move inside it")
            .with_code("E0463")
            .label("'" + name + "' still owns its target outside the callback")
            .note("a with_read or with_mut callback borrows the other owners it names until it returns")
            .help("call with_read or with_mut on '" + name + "' here, or move it outside the callback");
    }

    [[noreturn]] void own_callback(const IrNode& use, const IrNode& call) const {
        const auto& name = program_.symbols[use.symbol].name;
        auto error = Diagnostic(use.span, "'" + name + "' is used in its own " + program_.symbols[call.symbol].name +
                                              " callback, while it is borrowed")
            .with_code("E0463")
            .label("'" + name + "' is borrowed until this callback returns");
        error.label(call.operands.front().span, "borrowed here");
        error.help("use the value the callback receives instead");
        throw error;
    }

    [[noreturn]] void pinned_move(const IrNode& use, const Span& pinned) const {
        const auto& name = program_.symbols[use.symbol].name;
        auto error = Diagnostic(use.span, "'" + name + "' is borrowed by a deferred call and cannot move here")
            .with_code("E0463")
            .label("'" + name + "' moves while a deferred call still borrows it");
        error.label(pinned, "the deferred call that borrows it runs when this block ends");
        error.help("move it after the block of the defer ends, or defer the move instead");
        throw error;
    }

    [[noreturn]] void untracked(const IrNode& place) const {
        auto error = Diagnostic(place.span, "a UniquePointer in a field, a global or a capture cannot be copied out")
            .with_code("E0461")
            .label("the compiler cannot follow this owner");
        error.note("an owner in a field, a global or a closure's capture may be reached through other references, "
                   "so the compiler cannot check that it is used once");
        error.help("take it with move(), as in holder.owner.move(); the owner checks that move when it runs");
        throw error;
    }

    // A value of an owner type that is not a tracked place: a field, a
    // global, or a capture (a field of the closure's receiver).
    bool untracked_place(const IrNode& node) const {
        if (!owner_type(node.type)) return false;
        if (node.op == IrOp::Field) return true;
        if (node.op == IrOp::Load) return !tracked(node.symbol);
        return false;
    }

    void place(const IrNode& node, State& state, Use use) {
        if (!state.live) return;
        const auto found = state.facts.find(node.symbol);
        if (found != state.facts.end() && found->second.state != Own::Owned) moved_use(node, found->second);
        if (use == Use::Value || use == Use::Take)
            if (const auto pin = state.pins.find(node.symbol); pin != state.pins.end()) pinned_move(node, pin->second);
        if (use == Use::Value || use == Use::Take) state.facts[node.symbol] = {Own::Moved, node.span, capturing_};
    }

    void give(SymbolId id, State& state) {
        if (tracked(id) && state.live) state.facts.erase(id);
    }

    // The `$defer` locals that a cleanup among `nodes` uses only as the
    // receiver of with_read or with_mut: a deferred borrow, not a move.
    std::set<SymbolId> deferred_receivers(const std::vector<IrNode>& nodes) const {
        std::set<SymbolId> receivers;
        std::set<SymbolId> other;
        const std::function<void(const IrNode&, bool)> scan = [&](const IrNode& node, bool receiver) {
            if (node.op == IrOp::Load && tracked(node.symbol) && program_.symbols[node.symbol].name.starts_with("$defer"))
                (receiver ? receivers : other).insert(node.symbol);
            const auto* method = owner_method(node);
            const bool borrow = method && borrow_method(*method);
            for (std::size_t i = 0; i < node.operands.size(); ++i) scan(node.operands[i], borrow && i == 0);
            for (const auto& child : node.body) scan(child, false);
            for (const auto& child : node.alternative) scan(child, false);
        };
        for (const auto& node : nodes)
            if (node.op == IrOp::Cleanup) {
                for (const auto& child : node.body) scan(child, false);
                for (const auto& child : node.alternative) scan(child, false);
            }
        for (const auto id : other) receivers.erase(id);
        return receivers;
    }

    void statements(const std::vector<IrNode>& nodes, State& state) {
        const auto receivers = deferred_receivers(nodes);
        std::set<SymbolId> pinned_here;
        for (const auto& node : nodes) {
            // `defer owner.with_read(...)` hoists the receiver into a `$defer`
            // local; the owner is then borrowed, and pinned, until this block
            // ends.
            if (node.op == IrOp::Initialize && receivers.contains(node.symbol) && node.operands.size() == 1 &&
                node.operands.front().op == IrOp::Load && tracked(node.operands.front().symbol)) {
                const auto& owner = node.operands.front();
                place(owner, state, Use::Borrow);
                if (state.live && !state.pins.contains(owner.symbol)) {
                    state.pins[owner.symbol] = node.span;
                    pinned_here.insert(owner.symbol);
                }
                give(node.symbol, state);
                continue;
            }
            statement(node, state);
        }
        for (const auto id : pinned_here) state.pins.erase(id);
    }

    void statement(const IrNode& node, State& state) { value(node, state, Use::Value); }

    void loop(const IrNode& node, State& state) {
        // The condition is tested before each iteration, the body runs, then
        // the latch (alternative) runs after the body completes or continues.
        // The state at the head is the merge of every way to reach it, found
        // by iterating to a fixed point; a use that is wrong at the fixed
        // point is wrong on the first iteration that reaches it.
        // Each place can only go from owned towards moved, so the iteration
        // ends after at most two rounds per place.
        State head = state;
        for (;;) {
            State entry = head;
            loops_.push_back({});
            for (const auto& condition : node.operands) value(condition, entry, Use::Value);
            State exit = entry;
            State body = entry;
            statements(node.body, body);
            auto frame = std::move(loops_.back());
            loops_.pop_back();
            for (const auto& continued : frame.continues) body = merge(body, continued);
            statements(node.alternative, body);
            const State next = merge(head, body);
            if (same(next, head)) {
                // The loop leaves when its condition is false (for a `true`
                // condition, only through a break) or at a break.
                State never;
                never.live = false;
                State left = constant_true(node) ? never : exit;
                for (const auto& broke : frame.breaks) left = merge(left, broke);
                state = left;
                return;
            }
            head = next;
        }
    }

    static bool constant_true(const IrNode& loop) {
        return loop.operands.size() == 1 && loop.operands.front().op == IrOp::Boolean &&
               loop.operands.front().text == "true";
    }

    void value(const IrNode& node, State& state, Use use) {
        switch (node.op) {
        case IrOp::Load:
            for (const auto& operand : node.operands) value(operand, state, Use::Value);
            if (tracked(node.symbol)) {
                place(node, state, use);
            } else if (state.live && untracked_place(node) && use == Use::Value) {
                untracked(node);
            }
            return;
        case IrOp::ReferencePlace:
            // A reference to the binding lets the callee replace or keep the
            // owner, so it counts as a move.
            if (tracked(node.symbol)) place(node, state, Use::Value);
            for (const auto& operand : node.operands) value(operand, state, Use::Value);
            return;
        case IrOp::Field:
            for (const auto& operand : node.operands) value(operand, state, Use::Value);
            if (state.live && use == Use::Take)
                if (const auto borrowed = borrowed_fields_.find(node.symbol); borrowed != borrowed_fields_.end())
                    borrowed_move(node, borrowed->second);
            if (state.live && untracked_place(node) && use == Use::Value) untracked(node);
            return;
        case IrOp::Initialize:
            for (const auto& operand : node.operands) value(operand, state, Use::Value);
            give(node.symbol, state);
            return;
        case IrOp::Store: {
            if (node.operands.size() != 2) break;
            const auto& destination = node.operands.front();
            for (const auto& operand : destination.operands) value(operand, state, Use::Value);
            value(node.operands.back(), state, Use::Value);
            if (destination.op == IrOp::Load && state.live && tracked(destination.symbol))
                if (const auto pin = state.pins.find(destination.symbol); pin != state.pins.end())
                    pinned_move(destination, pin->second);
            if (destination.op == IrOp::Load) give(destination.symbol, state);
            return;
        }
        case IrOp::Call:
        case IrOp::VirtualCall: {
            const auto* method = owner_method(node);
            const auto* literal = borrowing_literal(node);
            for (std::size_t i = 0; i < node.operands.size(); ++i) {
                auto operand_use = Use::Value;
                if (i == 0 && method) operand_use = method->name == "move" ? Use::Take : Use::Borrow;
                if (literal && i == 1) {
                    callback(node, *literal, state);
                    continue;
                }
                value(node.operands[i], state, operand_use);
            }
            return;
        }
        case IrOp::Binary:
            if (node.text == "==" || node.text == "!=") {
                for (const auto& operand : node.operands) value(operand, state, Use::Compare);
                return;
            }
            break;
        case IrOp::Branch:
        case IrOp::SelectValue: {
            for (const auto& condition : node.operands)
                value(condition, state, owner_type(condition.type) ? Use::Compare : Use::Value);
            State yes = state;
            State no = state;
            if (node.op == IrOp::Branch) {
                statements(node.body, yes);
                statements(node.alternative, no);
            } else {
                for (const auto& item : node.body) value(item, yes, use);
                for (const auto& item : node.alternative) value(item, no, use);
            }
            state = merge(yes, no);
            return;
        }
        case IrOp::ShortCircuit: {
            for (const auto& operand : node.operands) value(operand, state, Use::Value);
            State right = state;
            for (const auto& item : node.body) value(item, right, Use::Value);
            state = merge(state, right);
            return;
        }
        case IrOp::Block:
        case IrOp::TaskScope:
            for (const auto& operand : node.operands) value(operand, state, Use::Value);
            statements(node.body, state);
            return;
        case IrOp::ScopedValue:
        case IrOp::ComparisonChain:
            for (std::size_t i = 0; i < node.body.size(); ++i)
                value(node.body[i], state, i + 1 == node.body.size() ? use : Use::Value);
            return;
        case IrOp::Loop:
            loop(node, state);
            return;
        case IrOp::Break:
        case IrOp::Continue:
            if (state.live && !loops_.empty()) {
                auto& frame = loops_.back();
                (node.op == IrOp::Break ? frame.breaks : frame.continues).push_back(state);
            }
            state.live = false;
            return;
        case IrOp::Return:
        case IrOp::Fail:
        case IrOp::TrapMessage:
            for (const auto& operand : node.operands) value(operand, state, Use::Value);
            state.live = false;
            return;
        case IrOp::Allocate:
            // Specialization makes a closure an allocation of its closure
            // class, whose operands are the captures.
            if (closure_class(node) == no_symbol) break;
            [[fallthrough]];
        case IrOp::MakeClosure: {
            // Its operands are what the closure captures; capturing an owner
            // moves it into the closure.
            const bool outer = capturing_;
            capturing_ = true;
            for (const auto& operand : node.operands) value(operand, state, Use::Value);
            capturing_ = outer;
            return;
        }
        case IrOp::Cleanup: {
            // A cleanup runs at its block's exits. `defer` hoisted what it
            // reads into locals of its own when it was registered, and only
            // the cleanup reads them, so it is checked here, without effect.
            State later = state;
            statements(node.body, later);
            State returned = state;
            statements(node.alternative, returned);
            return;
        }
        default:
            break;
        }
        // Any other operation. This is conservative, not default-deny:
        // - one with a body or an alternative, whose control flow this pass
        //   does not know, stops the compilation (the CLI reports the
        //   logic_error as an error), since an owner could be used out of
        //   order there;
        // - one with operands only evaluates them left to right as values,
        //   so an owner among them moves. That can reject a program that is
        //   correct, never accept one that uses a moved owner; it does not
        //   check that the operation is one this pass was written for.
        if (!node.body.empty() || !node.alternative.empty()) {
            throw std::logic_error("ownership check: an operation with a body that it does not handle");
        }
        for (const auto& operand : node.operands) value(operand, state, Use::Value);
    }

    // A closure literal given to with_read or with_mut: it is made, called
    // and dropped by that call, so the owners it captures are borrowed for
    // the call, not moved. Its own receiver is E0463 there. Other captures
    // are values, as for any closure.
    void callback(const IrNode& call, const IrNode& literal, State& state) {
        const auto& receiver = call.operands.front();
        for (const auto& capture : literal.operands) {
            if (capture.op == IrOp::Load && tracked(capture.symbol)) {
                if (receiver.op == IrOp::Load && receiver.symbol == capture.symbol && state.live)
                    own_callback(capture, call);
                place(capture, state, Use::Borrow);
                continue;
            }
            const bool outer = capturing_;
            capturing_ = true;
            value(capture, state, Use::Value);
            capturing_ = outer;
        }
    }

    struct LoopFrame {
        std::vector<State> breaks;
        std::vector<State> continues;
    };

    const IrProgram& program_;
    const InstantiationOrigins* origins_ = nullptr;
    std::vector<LoopFrame> loops_;
    // Every with_read and with_mut call outside the pointer implementation.
    std::vector<BorrowCall> borrows_;
    // The capture fields of with_read and with_mut callback literals that
    // borrow an owner, with the owner they borrow.
    std::map<SymbolId, SymbolId> borrowed_fields_;
    bool capturing_ = false;
};

} // namespace

bool unique_owner_type(const IrProgram& program, const IrType& type) {
    return type.kind == TypeKind::Object && pointer_class(program, type.symbol) == PointerKind::Unique;
}

bool holds_unique_owner(const IrProgram& program, const IrType& type) {
    if (unique_owner_type(program, type)) return true;
    if (type.kind == TypeKind::Callable) return false;
    if (type.kind == TypeKind::Enum && type.arguments.empty())
        if (const auto payload = library_optional_payload(program, type.symbol); payload && holds_unique_owner(program, *payload))
            return true;
    return std::ranges::any_of(type.arguments, [&](const IrType& part) { return holds_unique_owner(program, part); });
}

void check_ownership(const IrProgram& program, const InstantiationOrigins* origins) { Checker(program, origins).check(); }

} // namespace neura
