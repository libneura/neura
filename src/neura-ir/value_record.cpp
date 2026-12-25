#include "value_record.hpp"

#include "attributes.hpp"
#include "inline_limit.hpp"
#include "optional_layout.hpp"

#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

namespace neura {

std::string record_qualified_name(const IrProgram& program, SymbolId record) {
    std::string qualified = program.symbols[record].name;
    for (auto owner = program.symbols[record].owner;
         owner != no_symbol && program.symbols[owner].kind != SymbolKind::File; owner = program.symbols[owner].owner) {
        if (!is_static_scope(program.symbols[owner])) qualified = program.symbols[owner].name + "." + qualified;
    }
    return qualified;
}

bool anonymous_record_name(std::string_view name) {
    if (!name.starts_with(anonymous_record_prefix) || !name.ends_with(")")) return false;
    return name.find(':') == std::string_view::npos;
}

std::vector<std::string> anonymous_record_fields(std::string_view name) {
    std::vector<std::string> result;
    if (!anonymous_record_name(name)) return result;
    name.remove_prefix(anonymous_record_prefix.size());
    name.remove_suffix(1);
    while (!name.empty()) {
        const auto comma = name.find(", ");
        result.emplace_back(name.substr(0, comma));
        if (comma == std::string_view::npos) break;
        name.remove_prefix(comma + 2);
    }
    return result;
}

std::string anonymous_record_text(std::string_view name, const std::vector<std::string>& arguments) {
    const auto fields = anonymous_record_fields(name);
    if (fields.size() != arguments.size()) return std::string(name);
    std::string result(anonymous_record_prefix);
    for (std::size_t i = 0; i < fields.size(); ++i) result += (i ? ", " : "") + fields[i] + ": " + arguments[i];
    return result + ")";
}

namespace {

IrNode make_node(IrOp op, IrType type, const Span& span) {
    IrNode node;
    node.op = op;
    node.type = std::move(type);
    node.span = span;
    return node;
}

class RecordEraser {
public:
    explicit RecordEraser(IrProgram& program) : program_(program) {}

    void run() {
        if (program_.records_erased) return;
        program_.records_erased = true;
        const auto original = program_.symbols.size();
        for (SymbolId id = 0; id < original; ++id) {
            if (!record_declaration(program_, id)) continue;
            // A generic template has no values after specialization.
            if (!program_.symbols[id].generics.empty()) continue;
            records_.insert(id);
        }
        if (records_.empty()) return;
        // Each method takes the record as its first parameter, `$instance`,
        // and becomes a static function of the record.
        for (SymbolId id = 0; id < original; ++id) {
            auto& item = program_.symbols[id];
            if (item.kind != SymbolKind::Function || !records_.contains(item.owner)) continue;
            const auto record = item.owner;
            if (item.name == "init") {
                constructors_.insert(id);
                continue;
            }
            IrSymbol parameter{};
            parameter.kind = SymbolKind::Parameter;
            parameter.name = "$instance";
            parameter.span = item.span;
            parameter.owner = id;
            parameter.constant = true;
            parameter.type = program_.symbols[record].type;
            // A `mut` method receives the caller's place, borrowed in the
            // record's box (Types.md, Records).
            if (const auto* box = find_attribute(item, AttributeId::FunctionMut)) {
                parameter.type = box->value.type;
                mut_.emplace(id, box_value(box->value.type.symbol));
            }
            const auto added = static_cast<SymbolId>(program_.symbols.size());
            program_.symbols.push_back(std::move(parameter));
            // Making the scope adds a symbol, which moves the symbols, so it
            // comes before the reference to the method.
            const auto scope = static_scope(record);
            auto& method = program_.symbols[id];
            method.parameters.insert(method.parameters.begin(), added);
            method.owner = scope;
            method.overrides = no_symbol;
            receivers_.emplace(id, added);
            methods_.insert(id);
            by_name_[{record, method.name}].push_back(id);
        }
        // A record is no class at run time: it implements nothing that
        // dispatch could reach, and it has no constructor body.
        for (const auto record : records_) {
            program_.symbols[record].interfaces.clear();
            program_.symbols[record].base = no_symbol;
        }
        std::erase_if(program_.bodies, [&](const IrBody& body) { return constructors_.contains(body.owner); });
        for (auto& body : program_.bodies) {
            owner_ = body.owner;
            nodes(body.instructions);
        }
        owner_ = no_symbol;
        for (auto& constant : program_.static_constants) node(constant.value);
    }

private:
    // The `$static` scope of `record`, made when it has none.
    SymbolId static_scope(SymbolId record) {
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            if (program_.symbols[id].owner == record && is_static_scope(program_.symbols[id])) return id;
        }
        IrSymbol scope{};
        scope.kind = SymbolKind::Module;
        scope.name = static_scope_name;
        scope.span = program_.symbols[record].span;
        scope.owner = record;
        scope.constant = true;
        const auto id = static_cast<SymbolId>(program_.symbols.size());
        program_.symbols.push_back(std::move(scope));
        program_.symbols[id].type = {TypeKind::Module, static_scope_name, id, {}};
        return id;
    }

    void nodes(std::vector<IrNode>& items) {
        for (auto& item : items) node(item);
    }

    void node(IrNode& item) {
        const bool record_operand = !item.operands.empty() && item.operands.front().type.kind == TypeKind::Record;
        nodes(item.operands);
        nodes(item.body);
        nodes(item.alternative);
        switch (item.op) {
        case IrOp::Receiver:
            if (!records_.contains(item.symbol)) break;
            {
                const auto found = receivers_.find(owner_);
                if (found == receivers_.end())
                    throw std::logic_error("a record's receiver outside its methods");
                const auto record_type = item.type;
                auto load = make_node(IrOp::Load, program_.symbols[found->second].type, item.span);
                load.symbol = found->second;
                load.inline_site = item.inline_site;
                item = std::move(load);
                if (const auto borrowed = mut_.find(owner_); borrowed != mut_.end())
                    item = borrowed_value(std::move(item), borrowed->second, record_type);
            }
            break;
        case IrOp::Field:
            if (!record_operand) break;
            item.op = IrOp::Project;
            item.text = std::to_string(record_component_index(program_, item.symbol));
            item.symbol = no_symbol;
            break;
        case IrOp::ReferencePlace:
            // `&instance` in a `mut` method: the box the method received.
            if (item.symbol == no_symbol && item.operands.size() == 1 && item.operands.front().op == IrOp::Field &&
                item.operands.front().operands.size() == 1 && mut_.contains(owner_) &&
                item.operands.front().symbol == mut_.at(owner_) &&
                item.operands.front().operands.front().type == item.type) {
                auto box = std::move(item.operands.front().operands.front());
                item = std::move(box);
            }
            break;
        case IrOp::Allocate:
            if (!constructors_.contains(item.symbol)) break;
            item.op = IrOp::Tuple;
            item.symbol = no_symbol;
            break;
        case IrOp::VirtualCall:
            if (methods_.contains(item.symbol)) {
                item.op = IrOp::Call;
                if (const auto borrowed = mut_.find(item.symbol); borrowed != mut_.end() && !item.operands.empty())
                    borrow_receiver(item.operands.front(), item.symbol, borrowed->second);
            } else if (record_operand) {
                const auto record = item.operands.front().type.symbol;
                // A value member reached through a type parameter at the
                // record: the record's own value member, as written on it.
                if (const auto member = value_member(record, item)) {
                    item.op = *member;
                    item.symbol = no_symbol;
                    break;
                }
                // A call through an interface the record implements, from
                // code generic over a type parameter bound by it: the
                // record's own method, called directly.
                item.symbol = implementation(record, item.symbol, item.type);
                item.op = IrOp::Call;
            }
            break;
        default:
            break;
        }
    }

    // The value member (equals, hash_code, to_string) that a call of
    // `call.symbol` on a record names, when the record has no method of
    // that name: the same operation lowering gives it on the record
    // itself, with every operand of the record's type.
    std::optional<IrOp> value_member(SymbolId record, const IrNode& call) const {
        const auto& name = program_.symbols[call.symbol].name;
        if (by_name_.contains({record, name})) return std::nullopt;
        const auto op = name == "equals" ? IrOp::ValueEquals : name == "hash_code" ? IrOp::ValueHash
                      : name == "to_string" ? IrOp::ValueText : IrOp::Pending;
        if (op == IrOp::Pending || call.operands.size() != (op == IrOp::ValueEquals ? 2U : 1U)) return std::nullopt;
        for (const auto& operand : call.operands)
            if (operand.type != call.operands.front().type) return std::nullopt;
        return op;
    }

    // The method of `record` that implements `requirement`: its own method
    // of that name and arity (the receiver now its first parameter). The
    // alternatives of `convert` differ by their result alone, so the call's
    // result type selects among the head and its alternatives (Types.md,
    // Conversions).
    SymbolId implementation(SymbolId record, SymbolId requirement, const IrType& result) const {
        const auto& wanted = program_.symbols[requirement];
        const auto found = by_name_.find({record, wanted.name});
        if (found == by_name_.end()) throw std::logic_error("a record has no method for " + wanted.name);
        std::vector<SymbolId> candidates;
        for (const auto method : found->second) {
            if (program_.symbols[method].parameters.size() != wanted.parameters.size() + 1) continue;
            candidates.push_back(method);
            for (const auto alternative : methods_)
                if (program_.symbols[alternative].overload_group == method && alternative != method)
                    candidates.push_back(alternative);
        }
        if (candidates.size() == 1) return candidates.front();
        for (const auto method : candidates)
            if (program_.symbols[method].type == result) return method;
        throw std::logic_error("a record has no method for " + wanted.name + " that returns the call's type");
    }

    // The `$value` field of the borrow box `box`.
    SymbolId box_value(SymbolId box) const {
        for (SymbolId id = 0; id < program_.symbols.size(); ++id)
            if (program_.symbols[id].owner == box && program_.symbols[id].kind == SymbolKind::Field &&
                program_.symbols[id].name == "$value")
                return id;
        throw std::logic_error("a mut method's borrow box has no value field");
    }

    // The record that the borrow `box` holds.
    IrNode borrowed_value(IrNode box, SymbolId value, const IrType& type) const {
        auto field = make_node(IrOp::Field, type, box.span);
        field.symbol = value;
        field.inline_site = box.inline_site;
        field.operands.push_back(std::move(box));
        return field;
    }

    // The receiver of a call of the `mut` method `method`: the place, which
    // the call borrows. A record that a box already holds (an `&R`
    // parameter, or the receiver of the `mut` method being erased) passes
    // that box; any other place is borrowed here.
    void borrow_receiver(IrNode& receiver, SymbolId method, SymbolId value) const {
        const auto box = program_.symbols[program_.symbols[method].parameters.front()].type;
        auto* place = &receiver;
        while (place->op == IrOp::ScopedValue && !place->body.empty()) place = &place->body.back();
        if (place->op == IrOp::Field && place->symbol != no_symbol &&
            program_.symbols[place->symbol].name == "$value" && place->operands.size() == 1 &&
            place->operands.front().type == box) {
            auto held = std::move(place->operands.front());
            *place = std::move(held);
            receiver.type = box;
            return;
        }
        (void)value;
        auto reference = make_node(IrOp::ReferencePlace, box, receiver.span);
        reference.symbol = place->symbol;
        reference.operands.push_back(std::move(receiver));
        receiver = std::move(reference);
    }

    IrProgram& program_;
    std::map<SymbolId, SymbolId> mut_;
    std::map<std::pair<SymbolId, std::string>, std::vector<SymbolId>> by_name_;
    std::set<SymbolId> records_;
    std::set<SymbolId> constructors_;
    std::set<SymbolId> methods_;
    std::map<SymbolId, SymbolId> receivers_;
    SymbolId owner_ = no_symbol;
};

} // namespace

void erase_value_records(IrProgram& program) { RecordEraser(program).run(); }

namespace {

// A walk from one record through what it holds inline, to find it again.
class RecordCycle {
public:
    RecordCycle(const IrProgram& program, SymbolId start) : program_(program), start_(start) {}

    // The path back to the start, as "next: Node?", or nothing.
    std::optional<std::vector<std::string>> find() {
        seen_.insert(start_);
        if (components(program_.symbols[start_].type)) return path_;
        return std::nullopt;
    }

private:
    bool components(const IrType& record) {
        const auto fields = record_fields(program_, record.symbol);
        const auto types = record_component_types(program_, record);
        for (std::size_t i = 0; i < types.size(); ++i) {
            path_.push_back(program_.symbols[fields[i]].name + ": " + spell(types[i]));
            if (holds(types[i])) return true;
            path_.pop_back();
        }
        return false;
    }

    // A type as written: an optional instance as `T?`.
    std::string spell(const IrType& type) const {
        if (const auto payload = written_optional(type)) return spell(*payload) + "?";
        // A generic declaration's type, written with its arguments.
        if ((type.kind == TypeKind::Record || type.kind == TypeKind::Object || type.kind == TypeKind::Enum) &&
            !type.arguments.empty() && type.symbol < program_.symbols.size() &&
            !anonymous_record_name(program_.symbols[type.symbol].name)) {
            std::string text = program_.symbols[type.symbol].name + "<";
            for (std::size_t i = 0; i < type.arguments.size(); ++i) text += (i ? ", " : "") + spell(type.arguments[i]);
            return text + ">";
        }
        if (type.kind == TypeKind::Enum)
            if (const auto found = program_.optional_instances.find(type.symbol);
                found != program_.optional_instances.end())
                return spell(found->second) + "?";
        if (type.kind == TypeKind::Tuple) {
            std::string text = "(";
            for (std::size_t i = 0; i < type.arguments.size(); ++i)
                text += (i ? ", " : "") + spell(type.arguments[i]);
            return text + (type.arguments.size() == 1 ? ",)" : ")");
        }
        return describe_shape(program_, type);
    }

    bool holds(const IrType& type) {
        if (type.kind == TypeKind::Table && type.arguments.size() == 2) return holds(type.arguments.back());
        if (type.kind == TypeKind::Tuple) {
            for (const auto& element : type.arguments)
                if (holds(element)) return true;
            return false;
        }
        if (type.kind == TypeKind::Record) {
            if (type.symbol == start_) return true;
            if (!seen_.insert(type.symbol).second) return false;
            return components(type);
        }
        // An optional holds its payload inline; a payload enum boxes the
        // payload that closes a cycle through it. In a generic record's
        // declaration an optional is still the library's generic enum.
        if (const auto payload = written_optional(type)) return holds(*payload);
        if (type.kind == TypeKind::Enum) {
            const auto found = program_.optional_instances.find(type.symbol);
            if (found == program_.optional_instances.end() || !seen_.insert(type.symbol).second) return false;
            return holds(found->second);
        }
        return false;
    }

    // `T?` before specialization: the library's Optional<T>.
    std::optional<IrType> written_optional(const IrType& type) const {
        if (type.kind != TypeKind::Enum || type.arguments.size() != 1 || !is_library_optional(program_, type.symbol))
            return std::nullopt;
        return type.arguments.front();
    }

    const IrProgram& program_;
    SymbolId start_;
    std::set<SymbolId> seen_;
    std::vector<std::string> path_;
};

void report_record_cycle(const IrProgram& program, SymbolId id) {
    const auto path = RecordCycle(program, id).find();
    if (!path) return;
    const auto& record = program.symbols[id];
    std::string through;
    for (const auto& step : *path) through += (through.empty() ? "" : ", then ") + step;
    throw Diagnostic(record.span, "the record " + record.name + " contains itself").with_code("E0448")
        .label("a record is stored inline, so it would have no finite size")
        .note("it holds itself through " + through)
        .help("link through a class, a list, or an enum of your own, which boxes a payload that "
              "holds the enum; a record and 'T?' are never boxed");
}

} // namespace

void check_record_containment(const IrProgram& program) {
    for (SymbolId id = 0; id < program.symbols.size(); ++id)
        if (record_declaration(program, id) && program.symbols[id].generics.empty()) report_record_cycle(program, id);
}

void check_generic_record_containment(const IrProgram& program) {
    for (SymbolId id = 0; id < program.symbols.size(); ++id)
        if (record_declaration(program, id) && !program.symbols[id].generics.empty()) report_record_cycle(program, id);
}

} // namespace neura
