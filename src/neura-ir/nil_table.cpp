#include "nil_table.hpp"

#include "attributes.hpp"
#include "reference_storage.hpp"
#include "tags.hpp"

#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace neura {
namespace {

enum class State : std::uint8_t { Present, Unknown, Nil };

const char* state_name(State state) {
    switch (state) {
    case State::Present: return "present";
    case State::Unknown: return "unknown";
    case State::Nil: return "nil";
    }
    return "present";
}

bool reference_type(const IrType& type) {
    return type.kind == TypeKind::Object && !is_primitive_reference(type) && !type.name.starts_with("$box");
}

// `Optional<C>` for a reference type `C`: the generic form, or a specialized
// instance (`optional_instances`: the instances whose `Some` holds a reference).
bool optional_reference(const std::set<SymbolId>& optional_instances, const IrType& type) {
    if (type.kind != TypeKind::Enum) return false;
    if (type.name == "Optional") return type.arguments.size() == 1 && reference_type(type.arguments.front());
    return type.name.starts_with("Optional<") && optional_instances.contains(type.symbol);
}

// The element type of an array or list of references, if `type` is one.
const IrType* reference_element(const IrType& type) {
    if ((type.kind == TypeKind::Array || type.kind == TypeKind::List) && type.arguments.size() == 1 &&
        reference_type(type.arguments.front()))
        return &type.arguments.front();
    return nullptr;
}

std::string type_text(const IrType& type) {
    std::string text;
    if (type.kind == TypeKind::Array) text = "array";
    else if (type.kind == TypeKind::List) text = "list";
    else text = type.name;
    if (!type.arguments.empty()) {
        text += '<';
        for (std::size_t i = 0; i < type.arguments.size(); ++i) {
            if (i) text += ", ";
            text += type_text(type.arguments[i]);
        }
        text += '>';
    }
    return text;
}

void print_quoted(std::ostream& output, const std::string& text) {
    output << '"';
    for (const char c : text) {
        if (c == '"' || c == '\\') output << '\\';
        output << c;
    }
    output << '"';
}

void print_at(std::ostream& output, const Span& span) {
    if (span.file.empty()) return;
    output << " at ";
    print_quoted(output, span.file);
    output << ':' << span.line << ':' << span.column;
}

// Where a declaration is written, and whether it is exported.
void print_declared(std::ostream& output, const IrSymbol& symbol) {
    if (!symbol.span.file.empty()) {
        output << " declared ";
        print_quoted(output, symbol.span.file);
        output << ':' << symbol.span.line << ':' << symbol.span.column;
    }
    if (symbol.exported) output << " export";
}

const char* kind_name(SymbolKind kind) {
    switch (kind) {
    case SymbolKind::Parameter: return "parameter";
    case SymbolKind::Local: return "local";
    case SymbolKind::Field: return "field";
    case SymbolKind::Global: return "global";
    case SymbolKind::Function: return "result";
    default: return "declaration";
    }
}

using SpanKey = std::tuple<std::string, std::size_t, std::size_t>;

SpanKey key_of(const Span& span) { return {span.file, span.offset, span.length}; }

// A source of values for a slot: a fixed state, or the state of another slot.
struct Atom {
    State state = State::Present;
    std::string reason;
    Span span;
    std::optional<std::size_t> slot;
};

struct Value {
    std::vector<Atom> atoms;
    // The values written into a collection literal's elements.
    std::vector<Atom> elements;
    // The element slot of the declaration the value was read from.
    std::optional<std::size_t> element_slot;
};

struct Contribution {
    std::size_t destination;
    Atom atom;
    std::string edge;
};

struct Slot {
    SymbolId symbol;
    bool element;
    State state = State::Present;
    std::string reason;
    Span at;
    std::optional<std::size_t> from;
};

class Table {
public:
    explicit Table(const IrProgram& program) : program_(program) {
        for (const auto& [span, binding] : program.non_nil_uses) narrowed_.insert(key_of(span));
        for (const auto& item : program.symbols) {
            if (item.kind == SymbolKind::Module || item.kind == SymbolKind::File) module_spans_.insert(key_of(item.span));
            if (item.kind == SymbolKind::Function && find_attribute(item, AttributeId::Generated))
                generated_sites_.insert({item.owner, key_of(item.span)});
            if (item.kind == SymbolKind::Variant && item.name == "Some" && item.payload_types.size() == 1 &&
                reference_type(item.payload_types.front()))
                optional_instances_.insert(item.owner);
        }
        for (SymbolId id = 0; id < program.symbols.size(); ++id) add_slots(id);
        link_overrides();
        for (const auto& body : program.bodies) {
            if (body.owner >= program.symbols.size() || in_template(body.owner)) continue;
            function_ = body.owner;
            // A generated body (a record's equals, hash_code and to_string,
            // and the copies of them made under another name at the same
            // place) compares each reference field with nil to tolerate it;
            // that is not evidence from the author that the field holds nil.
            const auto& owner = program.symbols[body.owner];
            generated_ = generated_sites_.contains({owner.owner, key_of(owner.span)});
            for (const auto& node : body.instructions) visit(node);
        }
        seed_unstored_fields();
        solve();
    }

    void print(std::ostream& output) const {
        output << "nil_table {\n";
        for (const auto& [id, reason] : optionals_) {
            const auto& symbol = program_.symbols[id];
            output << "  " << kind_name(symbol.kind) << " %" << id << ' ';
            print_quoted(output, symbol.name);
            output << " : " << type_text(symbol.type);
            print_declared(output, symbol);
            output << " optional\n";
        }
        for (const auto& slot : slots_) {
            const auto& symbol = program_.symbols[slot.symbol];
            output << "  " << kind_name(symbol.kind) << " %" << slot.symbol << (slot.element ? "[]" : "") << ' ';
            print_quoted(output, symbol.name);
            const auto* element = reference_element(symbol.type);
            output << " : " << type_text(slot.element && element ? *element : symbol.type);
            print_declared(output, symbol);
            output << ' ' << state_name(slot.state);
            if (slot.state != State::Present) {
                output << " reason=" << slot.reason;
                if (slot.from) {
                    const auto& source = slots_[*slot.from];
                    output << " from=%" << source.symbol << (source.element ? "[]" : "");
                }
                print_at(output, slot.at);
            }
            output << '\n';
        }
        output << "}\n";
        output << "nil_reads {\n";
        for (const auto& [span, slot, narrowed] : reads_) {
            const auto& source = slots_[slot];
            output << "  read %" << source.symbol << (source.element ? "[]" : "") << ' '
                   << (narrowed ? "narrowed" : "plain");
            print_at(output, span);
            output << '\n';
        }
        output << "}\n";
        output << "nil_equals {\n";
        for (const auto& call : equals_calls_) {
            // The argument's state, and the declaration it came through.
            auto state = State::Present;
            const Slot* from = nullptr;
            for (const auto& atom : call.argument.atoms) {
                const auto atom_state = atom.slot ? slots_[*atom.slot].state : atom.state;
                const Slot* through = atom.slot ? &slots_[*atom.slot] : nullptr;
                if (atom_state > state) {
                    state = atom_state;
                    from = through;
                } else if (atom_state == state && !from) {
                    from = through;
                }
            }
            output << "  call " << call.kind << ' ' << state_name(state);
            if (from && state != State::Present) output << " from=%" << from->symbol << (from->element ? "[]" : "");
            print_at(output, call.span);
            output << '\n';
        }
        output << "}\n";
        print_constructors(output);
    }

private:
    const IrProgram& program_;
    std::vector<Slot> slots_;
    std::map<std::pair<SymbolId, bool>, std::size_t> index_;
    std::vector<std::pair<SymbolId, std::string>> optionals_;
    std::vector<Contribution> contributions_;
    std::set<SpanKey> narrowed_;
    std::set<SpanKey> module_spans_;
    std::set<SymbolId> optional_instances_;
    mutable std::set<SymbolId> helper_stored_;
    struct EqualsCall {
        Span span;
        const char* kind;
        Value argument;
    };
    std::vector<EqualsCall> equals_calls_;
    std::set<std::pair<SymbolId, SpanKey>> generated_sites_;
    bool generated_ = false;
    std::multiset<SymbolId> tested_;
    std::set<std::size_t> stored_;
    std::vector<std::tuple<Span, std::size_t, bool>> reads_;
    SymbolId function_ = no_symbol;

    const IrSymbol& symbol(SymbolId id) const { return program_.symbols[id]; }
    bool valid(SymbolId id) const { return id != no_symbol && id < program_.symbols.size(); }

    // A declaration inside a generic class or function: specialization gives
    // each instance its own symbols, so the template's are not listed.
    bool in_template(SymbolId id) const {
        for (auto scope = id; valid(scope); scope = symbol(scope).owner) {
            const auto& item = symbol(scope);
            if (!item.generics.empty() || item.kind == SymbolKind::TypeParameter) return true;
            if (is_static_scope(item)) return false;
        }
        return false;
    }

    void add_slots(SymbolId id) {
        const auto& item = symbol(id);
        switch (item.kind) {
        case SymbolKind::Parameter:
        case SymbolKind::Local:
        case SymbolKind::Field:
        case SymbolKind::Global:
        case SymbolKind::Function: break;
        default: return;
        }
        if (in_template(id) || item.external) return;
        if (optional_reference(optional_instances_, item.type)) {
            optionals_.emplace_back(id, "optional");
            return;
        }
        if (reference_type(item.type)) {
            index_.emplace(std::pair{id, false}, slots_.size());
            slots_.push_back(Slot{id, false, State::Present, {}, {}, std::nullopt});
        }
        if (reference_element(item.type)) {
            index_.emplace(std::pair{id, true}, slots_.size());
            slots_.push_back(Slot{id, true, State::Present, {}, {}, std::nullopt});
        }
    }

    std::optional<std::size_t> slot_of(SymbolId id, bool element = false) const {
        const auto found = index_.find({id, element});
        if (found == index_.end()) return std::nullopt;
        return found->second;
    }

    void contribute(std::size_t destination, const Atom& atom, const std::string& edge) {
        contributions_.push_back({destination, atom, edge});
    }

    // A value written into a declaration: into its own slot, and, for an
    // array or list of references, into its element slot.
    void flow(SymbolId id, const Value& value, const std::string& edge) {
        if (!valid(id)) return;
        if (const auto slot = slot_of(id)) {
            stored_.insert(*slot);
            for (const auto& atom : value.atoms) contribute(*slot, atom, edge);
        }
        if (const auto element = slot_of(id, true)) {
            for (const auto& atom : value.elements) contribute(*element, atom, "element");
            if (value.element_slot && *value.element_slot != *element) {
                // A collection is a reference: both declarations see the same elements.
                contribute(*element, Atom{State::Present, {}, {}, value.element_slot}, "alias");
                contribute(*value.element_slot, Atom{State::Present, {}, {}, element}, "alias");
            }
        }
    }

    void link_overrides() {
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (item.kind != SymbolKind::Function || !valid(item.overrides)) continue;
            const auto& base = symbol(item.overrides);
            link(slot_of(id), slot_of(item.overrides));
            for (std::size_t i = 0; i < item.parameters.size() && i < base.parameters.size(); ++i)
                link(slot_of(item.parameters[i]), slot_of(base.parameters[i]));
        }
    }

    void link(std::optional<std::size_t> first, std::optional<std::size_t> second) {
        if (!first || !second) return;
        contribute(*first, Atom{State::Present, {}, {}, second}, "override");
        contribute(*second, Atom{State::Present, {}, {}, first}, "override");
    }

    static Atom fixed(State state, std::string reason, const Span& span) {
        return Atom{state, std::move(reason), span, std::nullopt};
    }

    Value read(const IrNode& node, std::optional<std::size_t> slot, SymbolId id) {
        Value value;
        if (!slot) {
            value.atoms.push_back(fixed(State::Present, {}, node.span));
        } else if (narrowed_.contains(key_of(node.span))) {
            value.atoms.push_back(fixed(State::Present, {}, node.span));
        } else {
            value.atoms.push_back(Atom{State::Present, {}, node.span, slot});
        }
        value.element_slot = slot_of(id, true);
        return value;
    }

    // A read used as a receiver: listed for the count of reads that need an unwrap.
    void receiver(const IrNode& node) {
        if (node.op != IrOp::Load && node.op != IrOp::Field) return;
        if (const auto slot = slot_of(node.symbol)) reads_.emplace_back(node.span, *slot, narrowed_.contains(key_of(node.span)));
    }

    // `equals(other: class)` and its overrides. Under the revised rules an
    // equality operator tests absence first and calls `equals` only with two
    // present values, so no argument flows from an operator into `other`; a
    // written `a.equals(b)` with a `b` that can be absent does not check, so
    // it is listed instead of marking the parameter.
    bool equals_method(SymbolId callee) const {
        if (!valid(callee)) return false;
        const auto& item = symbol(callee);
        return item.kind == SymbolKind::Function && item.name == "equals" && item.parameters.size() == 1 &&
            item.type.kind == TypeKind::Bool && symbol(item.parameters.front()).type.kind == TypeKind::Object &&
            symbol(item.parameters.front()).type.name == "class";
    }

    void arguments(const IrNode& node, SymbolId callee, std::size_t first) {
        std::vector<Value> values;
        for (const auto& operand : node.operands) values.push_back(visit(operand));
        if (!valid(callee)) return;
        if (equals_method(callee) && values.size() >= 2) {
            // `a === b` lowers to the call `a.equals(b)` at the operator's span,
            // which ends where `b` ends; a written call ends at its `)`.
            const auto& argument = node.operands.back();
            const bool operator_call = argument.span.file == node.span.file &&
                argument.span.offset + argument.span.length == node.span.offset + node.span.length;
            equals_calls_.push_back({node.span, generated_ ? "generated" : operator_call ? "operator" : "written",
                                     values.back()});
            return;
        }
        const auto& parameters = symbol(callee).parameters;
        auto skip = first;
        if (values.size() == parameters.size() + 1 && skip == 0) skip = 1;
        for (std::size_t i = skip, p = 0; i < values.size() && p < parameters.size(); ++i, ++p)
            flow(parameters[p], values[i], "argument");
    }

    Value result_of(const IrNode& node, SymbolId callee) {
        Value value;
        if (!reference_type(node.type)) {
            value.atoms.push_back(fixed(State::Present, {}, node.span));
            return value;
        }
        if (valid(callee) && (symbol(callee).external || symbol(callee).host_binding)) {
            value.atoms.push_back(fixed(State::Unknown, "host-result", node.span));
            return value;
        }
        if (const auto slot = valid(callee) ? slot_of(callee) : std::nullopt) {
            value.atoms.push_back(Atom{State::Present, {}, node.span, slot});
        } else {
            value.atoms.push_back(fixed(State::Unknown, "unfollowed-result", node.span));
        }
        if (valid(callee)) value.element_slot = slot_of(callee, true);
        return value;
    }

    // The declaration a branch's condition tests with `is` (`class_is` of a
    // load or a field read), whose then-arm then holds a value that is not nil.
    static std::optional<SymbolId> tested_symbol(const IrNode& node) {
        if (node.operands.empty() || node.operands.front().op != IrOp::ClassIs || node.operands.front().operands.empty())
            return std::nullopt;
        const auto& value = node.operands.front().operands.front();
        if (value.op != IrOp::Load && value.op != IrOp::Field) return std::nullopt;
        return value.symbol;
    }

    void compared_with_nil(const IrNode& node) {
        if (generated_ || node.op != IrOp::Binary || (node.text != "==" && node.text != "!=") || node.operands.size() != 2)
            return;
        for (std::size_t i = 0; i < 2; ++i) {
            const auto& other = node.operands[1 - i];
            if (node.operands[i].op != IrOp::Nil) continue;
            if (other.op != IrOp::Load && other.op != IrOp::Field) continue;
            if (const auto slot = slot_of(other.symbol)) contribute(*slot, fixed(State::Nil, "compared-with-nil", node.span), "seed");
        }
    }

    Value last_of(const std::vector<IrNode>& nodes) {
        Value value;
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            auto item = visit(nodes[i]);
            if (i + 1 == nodes.size()) value = std::move(item);
        }
        return value;
    }

    static void join(Value& into, const Value& other) {
        into.atoms.insert(into.atoms.end(), other.atoms.begin(), other.atoms.end());
        into.elements.insert(into.elements.end(), other.elements.begin(), other.elements.end());
        if (!into.element_slot) into.element_slot = other.element_slot;
    }

    Value present(const IrNode& node) {
        Value value;
        value.atoms.push_back(fixed(State::Present, {}, node.span));
        return value;
    }

    Value opaque(const IrNode& node, const char* reason) {
        Value value;
        value.atoms.push_back(fixed(reference_type(node.type) ? State::Unknown : State::Present, reason, node.span));
        return value;
    }

    // The store of `value` into a place: a declaration, or an element of a
    // collection held by one.
    void store(const IrNode& destination, const Value& value) {
        switch (destination.op) {
        case IrOp::Load:
        case IrOp::Reference: flow(destination.symbol, value, "assignment"); return;
        case IrOp::Field:
            for (const auto& operand : destination.operands) visit(operand);
            flow(destination.symbol, value, "assignment");
            return;
        case IrOp::Index: {
            if (destination.operands.empty()) return;
            const auto collection = visit(destination.operands.front());
            for (std::size_t i = 1; i < destination.operands.size(); ++i) visit(destination.operands[i]);
            if (collection.element_slot)
                for (const auto& atom : value.atoms) contribute(*collection.element_slot, atom, "element");
            return;
        }
        default: visit(destination); return;
        }
    }

    Value visit(const IrNode& node) {
        switch (node.op) {
        case IrOp::Nil: {
            // Reflection's generated bodies carry the span of the module they
            // are generated for; their `nil` is not one the program wrote.
            if (module_spans_.contains(key_of(node.span))) return present(node);
            Value value;
            value.atoms.push_back(fixed(State::Nil, "nil", node.span));
            return value;
        }
        case IrOp::Load:
        case IrOp::Reference: return read(node, slot_of(node.symbol), node.symbol);
        case IrOp::Field: {
            if (!node.operands.empty()) {
                visit(node.operands.front());
                receiver(node.operands.front());
            }
            return read(node, slot_of(node.symbol), node.symbol);
        }
        case IrOp::Index: {
            if (node.operands.empty()) return present(node);
            const auto collection = visit(node.operands.front());
            for (std::size_t i = 1; i < node.operands.size(); ++i) visit(node.operands[i]);
            if (!reference_type(node.type)) return present(node);
            Value value;
            if (collection.element_slot) value.atoms.push_back(Atom{State::Present, {}, node.span, collection.element_slot});
            else value.atoms.push_back(fixed(State::Unknown, "unfollowed-element", node.span));
            return value;
        }
        case IrOp::Collection:
        case IrOp::RepeatCollection: {
            Value value = present(node);
            for (const auto& operand : node.operands) {
                auto item = visit(operand);
                if (node.op == IrOp::Collection || &operand == &node.operands.front())
                    value.elements.insert(value.elements.end(), item.atoms.begin(), item.atoms.end());
            }
            if (node.op == IrOp::RepeatCollection) value.elements.resize(std::min<std::size_t>(value.elements.size(), 1));
            return value;
        }
        case IrOp::Initialize: {
            auto value = node.operands.empty() ? Value{} : visit(node.operands.front());
            {
                // The value a static of class type starts with when it has no
                // initializer: a `nil` at the declaration itself.
                const auto& declared = symbol(node.symbol).span;
                if (!node.operands.empty() && node.operands.front().op == IrOp::Nil &&
                    node.operands.front().span.line == declared.line &&
                    node.operands.front().span.column == declared.column && node.operands.front().span.file == declared.file)
                    value.atoms = {fixed(State::Nil, "default-nil", declared)};
                flow(node.symbol, value, "initializer");
            }
            return present(node);
        }
        case IrOp::Store: {
            if (node.operands.size() < 2) return present(node);
            // The value is evaluated first, then the place.
            const auto value = visit(node.operands[1]);
            store(node.operands[0], value);
            return present(node);
        }
        case IrOp::Append: {
            if (node.operands.size() < 2) return last_of(node.operands);
            const auto collection = visit(node.operands[0]);
            const auto value = visit(node.operands[1]);
            if (collection.element_slot) {
                for (const auto& atom : value.atoms) contribute(*collection.element_slot, atom, "element");
            }
            return present(node);
        }
        case IrOp::Return: {
            if (node.operands.empty()) return present(node);
            const auto value = visit(node.operands.front());
            if (valid(function_) && symbol(function_).kind == SymbolKind::Function) flow(function_, value, "return");
            return present(node);
        }
        case IrOp::Call:
        case IrOp::ConformanceCall:
            arguments(node, node.symbol, 0);
            return result_of(node, node.symbol);
        case IrOp::VirtualCall:
            if (!node.operands.empty()) receiver(node.operands.front());
            arguments(node, node.symbol, 1);
            return result_of(node, node.symbol);
        case IrOp::Allocate:
            arguments(node, node.symbol, 0);
            return present(node);
        case IrOp::BaseInitialize:
            arguments(node, node.symbol, 1);
            return present(node);
        case IrOp::ExternalCall:
            for (const auto& operand : node.operands) visit(operand);
            return opaque(node, "host-result");
        case IrOp::CallClosure:
            for (const auto& operand : node.operands) visit(operand);
            return opaque(node, "function-value-result");
        case IrOp::AnyUnpack:
            for (const auto& operand : node.operands) visit(operand);
            return opaque(node, "any");
        case IrOp::EnumProject:
            for (const auto& operand : node.operands) visit(operand);
            return opaque(node, "enum-payload");
        case IrOp::Project:
            for (const auto& operand : node.operands) visit(operand);
            return opaque(node, "tuple-element");
        case IrOp::ClassCast:
            // A pattern's binding: the cast of a value that the enclosing
            // branch tested with `is`, which is false for nil.
            if (!node.operands.empty() && (node.operands.front().op == IrOp::Load || node.operands.front().op == IrOp::Field) &&
                tested_.contains(node.operands.front().symbol)) {
                visit(node.operands.front());
                return present(node);
            }
            [[fallthrough]];
        case IrOp::Convert:
        case IrOp::HookRead:
        case IrOp::HookAdmit:
            if (node.operands.empty()) return present(node);
            {
                auto value = visit(node.operands.front());
                for (std::size_t i = 1; i < node.operands.size(); ++i) visit(node.operands[i]);
                return value;
            }
        case IrOp::Binary:
            compared_with_nil(node);
            for (const auto& operand : node.operands) visit(operand);
            return present(node);
        case IrOp::ScopedValue:
            for (const auto& operand : node.operands) visit(operand);
            return last_of(node.body);
        case IrOp::SelectValue: {
            for (const auto& operand : node.operands) visit(operand);
            const auto tested = tested_symbol(node);
            if (tested) tested_.insert(*tested);
            auto value = last_of(node.body);
            if (tested) tested_.erase(tested_.find(*tested));
            join(value, last_of(node.alternative));
            return value;
        }
        case IrOp::Branch: {
            for (const auto& operand : node.operands) visit(operand);
            const auto tested = tested_symbol(node);
            if (tested) tested_.insert(*tested);
            for (const auto& item : node.body) visit(item);
            if (tested) tested_.erase(tested_.find(*tested));
            for (const auto& item : node.alternative) visit(item);
            return present(node);
        }
        case IrOp::Receiver:
        case IrOp::MakeClosure:
        case IrOp::String:
        case IrOp::Integer:
        case IrOp::Float:
        case IrOp::Boolean:
            for (const auto& operand : node.operands) visit(operand);
            return present(node);
        default:
            for (const auto& operand : node.operands) visit(operand);
            for (const auto& item : node.body) visit(item);
            for (const auto& item : node.alternative) visit(item);
            return opaque(node, "unfollowed-expression");
        }
    }

    // A field that nothing stores and that has no initializer starts without
    // a value; under the migration it is a field that may stay absent.
    void seed_unstored_fields() {
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            const auto& slot = slots_[i];
            if (slot.element || stored_.contains(i)) continue;
            const auto& item = symbol(slot.symbol);
            if (item.kind != SymbolKind::Field) continue;
            contribute(i, fixed(State::Nil, "never-stored", item.span), "seed");
        }
    }

    void solve() {
        bool changed = true;
        while (changed) {
            changed = false;
            for (const auto& contribution : contributions_) {
                auto& destination = slots_[contribution.destination];
                const auto& atom = contribution.atom;
                const auto state = atom.slot ? slots_[*atom.slot].state : atom.state;
                if (state <= destination.state) continue;
                destination.state = state;
                destination.at = atom.span;
                if (atom.slot) {
                    destination.reason = contribution.edge;
                    destination.from = atom.slot;
                } else {
                    destination.reason = atom.reason;
                    destination.from.reset();
                }
                changed = true;
            }
        }
    }

    // Constructors against the definite-initialization rules: the fields a
    // path through `init` leaves unassigned, and the uses of `instance`
    // before every such field is assigned (partial) or, in a class that can
    // be subclassed, a call that dispatches on it or passes it on.
    struct Walk {
        std::set<SymbolId> assigned;
        bool ended = false;
    };

    void print_constructors(std::ostream& output) const {
        output << "constructor_table {\n";
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& type = symbol(id);
            if (type.kind != SymbolKind::Class || in_template(id) || type.name.starts_with('$')) continue;
            std::vector<SymbolId> required;
            std::set<SymbolId> initialized;
            for (const auto& body : program_.bodies) {
                if (body.owner != id) continue;
                for (const auto& node : body.instructions)
                    if (node.op == IrOp::Initialize) initialized.insert(node.symbol);
            }
            // The fields the class's own bodies name as storage (`x` or
            // `instance.x`), and those its methods other than `init` assign.
            std::set<SymbolId> named;
            helper_stored_.clear();
            for (const auto& body : program_.bodies) {
                if (body.owner != id && (!valid(body.owner) || symbol(body.owner).owner != id)) continue;
                const bool helper = body.owner != id && symbol(body.owner).name != "init";
                for (const auto& node : body.instructions) storage_uses(node, named, helper);
            }
            std::vector<SymbolId> constructors;
            for (SymbolId member = 0; member < program_.symbols.size(); ++member) {
                const auto& item = symbol(member);
                if (item.owner != id) continue;
                // A field of optional type starts absent under the revised rules,
                // so a constructor need not assign it.
                const bool optional = item.type.kind == TypeKind::Enum &&
                    (item.type.name == "Optional" || item.type.name.starts_with("Optional<"));
                // A get-only accessor field whose storage the class never names
                // has nothing to initialize.
                const bool storage_unused = item.kind == SymbolKind::Field &&
                    find_attribute(item, AttributeId::AccessorGet) && !find_attribute(item, AttributeId::AccessorSet) &&
                    !named.contains(member);
                if (item.kind == SymbolKind::Field && !initialized.contains(member) && !optional && !storage_unused)
                    required.push_back(member);
                if (item.kind == SymbolKind::Function && item.name == "init") constructors.push_back(member);
            }
            const bool open = !has_tag(type, TagId::Final);
            if (constructors.empty() && !required.empty()) {
                output << "  class %" << id << ' ';
                print_quoted(output, type.name);
                output << (open ? " open" : " final") << " no-init";
                for (const auto field : required) print_unassigned(output, field);
                print_at(output, type.span);
                output << '\n';
            }
            for (const auto constructor : constructors) {
                const IrBody* body = nullptr;
                for (const auto& item : program_.bodies)
                    if (item.owner == constructor) body = &item;
                if (!body) continue;
                std::vector<std::set<SymbolId>> completions;
                Walk walk;
                std::vector<std::string> uses;
                walk_statements(body->instructions, walk, completions, required, open, uses, output, constructor);
                if (!walk.ended) completions.push_back(walk.assigned);
                std::set<SymbolId> unassigned;
                for (const auto& done : completions)
                    for (const auto field : required)
                        if (!done.contains(field)) unassigned.insert(field);
                output << "  init %" << constructor << " of %" << id << ' ';
                print_quoted(output, type.name);
                output << (open ? " open" : " final");
                for (const auto field : unassigned) print_unassigned(output, field);
                print_at(output, symbol(constructor).span);
                output << '\n';
                for (const auto& use : uses) output << use;
            }
        }
        output << "}\n";
    }

    void print_unassigned(std::ostream& output, SymbolId field) const {
        output << " unassigned=%" << field << ':';
        print_quoted(output, symbol(field).name);
        output << (reference_type(symbol(field).type) ? ":reference" : ":value");
        if (helper_stored_.contains(field)) output << ":helper";
    }

    // Collects the fields named as storage through the receiver, and, in a
    // helper's body, those it assigns.
    void storage_uses(const IrNode& node, std::set<SymbolId>& named, bool helper) const {
        if (node.op == IrOp::Field && !node.operands.empty() && is_receiver(node.operands.front())) named.insert(node.symbol);
        if (helper && node.op == IrOp::Store && node.operands.size() == 2 && node.operands[0].op == IrOp::Field &&
            !node.operands[0].operands.empty() && is_receiver(node.operands[0].operands.front()))
            helper_stored_.insert(node.operands[0].symbol);
        for (const auto& operand : node.operands) storage_uses(operand, named, helper);
        for (const auto& item : node.body) storage_uses(item, named, helper);
        for (const auto& item : node.alternative) storage_uses(item, named, helper);
    }

    static bool contains_receiver(const IrNode& node) {
        if (is_receiver(node)) return true;
        for (const auto& operand : node.operands)
            if (contains_receiver(operand)) return true;
        for (const auto& item : node.body)
            if (contains_receiver(item)) return true;
        for (const auto& item : node.alternative)
            if (contains_receiver(item)) return true;
        return false;
    }

    static bool is_receiver(const IrNode& node) { return node.op == IrOp::Receiver; }

    void note_use(std::vector<std::string>& uses, const char* rule, const char* what, SymbolId constructor,
                  const Span& span) const {
        std::string line = "  init %" + std::to_string(constructor) + ' ' + rule + ' ' + what;
        if (!span.file.empty()) {
            line += " at \"";
            for (const char c : span.file) {
                if (c == '"' || c == '\\') line += '\\';
                line += c;
            }
            line += "\":" + std::to_string(span.line) + ':' + std::to_string(span.column);
        }
        uses.push_back(line + '\n');
    }

    // The uses of `instance` in an expression, classified against the
    // fields assigned so far.
    void scan_uses(const IrNode& node, const Walk& walk, const std::vector<SymbolId>& required, bool open,
                   std::vector<std::string>& uses, SymbolId constructor) const {
        bool partial = false;
        for (const auto field : required)
            if (!walk.assigned.contains(field)) partial = true;
        const char* rule = partial ? "r2" : "r3";
        const auto escape = [&](const char* what) {
            if (partial || open) note_use(uses, rule, what, constructor, node.span);
        };
        switch (node.op) {
        case IrOp::VirtualCall:
            if (!node.operands.empty() && is_receiver(node.operands.front())) {
                if (partial || open) note_use(uses, rule, "dispatch-on-instance", constructor, node.span);
            }
            for (std::size_t i = 1; i < node.operands.size(); ++i)
                if (is_receiver(node.operands[i])) escape("instance-passed");
            break;
        case IrOp::Call: {
            const auto& parameters = valid(node.symbol) ? symbol(node.symbol).parameters : std::vector<SymbolId>{};
            const bool method = node.operands.size() == parameters.size() + 1;
            for (std::size_t i = 0; i < node.operands.size(); ++i) {
                if (!is_receiver(node.operands[i])) continue;
                if (i == 0 && method) {
                    if (partial) note_use(uses, "r2", "method-on-instance", constructor, node.span);
                } else {
                    escape("instance-passed");
                }
            }
            break;
        }
        case IrOp::BaseInitialize:
            // In the arguments of `super.init(...)` the instance is not yet
            // usable at all: no field of the class or its bases is set.
            for (std::size_t i = 1; i < node.operands.size(); ++i) {
                if (contains_receiver(node.operands[i])) {
                    note_use(uses, "r2", "in-base-initializer", constructor, node.span);
                    break;
                }
            }
            break;
        case IrOp::CallClosure:
        case IrOp::Allocate:
        case IrOp::Spawn:
        case IrOp::Append:
        case IrOp::Collection:
            for (const auto& operand : node.operands)
                if (is_receiver(operand)) escape("instance-passed");
            break;
        case IrOp::MakeClosure:
            for (const auto& operand : node.operands)
                if (is_receiver(operand)) escape("instance-captured");
            break;
        case IrOp::Store:
            if (node.operands.size() == 2 && is_receiver(node.operands[1])) escape("instance-stored");
            break;
        case IrOp::Return:
            if (!node.operands.empty() && is_receiver(node.operands.front())) escape("instance-returned");
            break;
        default: break;
        }
        for (const auto& operand : node.operands) scan_uses(operand, walk, required, open, uses, constructor);
        if (node.op == IrOp::Branch || node.op == IrOp::Block) return;
        for (const auto& item : node.body) scan_uses(item, walk, required, open, uses, constructor);
        for (const auto& item : node.alternative) scan_uses(item, walk, required, open, uses, constructor);
    }

    void walk_statements(const std::vector<IrNode>& nodes, Walk& walk, std::vector<std::set<SymbolId>>& completions,
                         const std::vector<SymbolId>& required, bool open, std::vector<std::string>& uses,
                         std::ostream& output, SymbolId constructor) const {
        for (const auto& node : nodes) {
            if (walk.ended) return;
            scan_uses(node, walk, required, open, uses, constructor);
            switch (node.op) {
            case IrOp::Store:
                if (node.operands.size() == 2 && node.operands[0].op == IrOp::Field &&
                    !node.operands[0].operands.empty() && is_receiver(node.operands[0].operands.front()))
                    walk.assigned.insert(node.operands[0].symbol);
                break;
            case IrOp::Return:
                completions.push_back(walk.assigned);
                walk.ended = true;
                break;
            case IrOp::Fail:
            case IrOp::TrapMessage:
                walk.ended = true;
                break;
            case IrOp::Branch: {
                Walk then = walk, otherwise = walk;
                walk_statements(node.body, then, completions, required, open, uses, output, constructor);
                walk_statements(node.alternative, otherwise, completions, required, open, uses, output, constructor);
                if (then.ended && otherwise.ended) {
                    walk.ended = true;
                } else if (then.ended) {
                    walk.assigned = otherwise.assigned;
                } else if (otherwise.ended) {
                    walk.assigned = then.assigned;
                } else {
                    std::set<SymbolId> both;
                    for (const auto field : then.assigned)
                        if (otherwise.assigned.contains(field)) both.insert(field);
                    walk.assigned = std::move(both);
                }
                break;
            }
            case IrOp::Block: {
                walk_statements(node.body, walk, completions, required, open, uses, output, constructor);
                break;
            }
            default: break;
            }
        }
    }
};

} // namespace

void print_nil_table(std::ostream& output, const IrProgram& program) {
    Table(program).print(output);
}

} // namespace neura
