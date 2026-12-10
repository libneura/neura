#include "legacy_optional.hpp"

#include "aggregate.hpp"
#include "attributes.hpp"
#include "host_binding.hpp"
#include "nir_format.hpp"
#include "reference_storage.hpp"

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace neura {
namespace {

const IrType bool_type{TypeKind::Bool, "bool", no_symbol, {}};
const IrType tag_type{TypeKind::Integer, "uint32", no_symbol, {}};

IrNode make(IrOp op, IrType type, const Span& span) {
    IrNode node;
    node.op = op;
    node.type = std::move(type);
    node.span = span;
    return node;
}

bool mentions_type_parameter(const IrType& type) {
    if (type.kind == TypeKind::TypeParameter) return true;
    for (const auto& argument : type.arguments) {
        if (mentions_type_parameter(argument)) return true;
    }
    return false;
}

// A type as a message names it.
std::string describe(const IrType& type) {
    std::string arguments;
    for (const auto& argument : type.arguments) arguments += (arguments.empty() ? "" : ", ") + describe(argument);
    if (is_function_value(type)) return "func(" + arguments + ")";
    if (type.name.empty()) return arguments.empty() ? "a value" : "(" + arguments + ")";
    return arguments.empty() ? type.name : type.name + "<" + arguments + ">";
}

[[noreturn]] void refuse(const std::string& what) {
    throw NirError(what + " in NeuraIR before 1.21, where a class type may hold nil, cannot be read as an "
                          "optional; rebuild the artifact from source with this compiler");
}

class Lifter {
public:
    Lifter(IrProgram& program, const std::vector<bool>& lifted, SymbolId optional)
        : program_(program), lifted_(lifted), optional_(optional) {
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = program_.symbols[id];
            if (item.owner != optional_ || item.kind != SymbolKind::Variant) continue;
            if (item.name == "None") none_ = id;
            if (item.name == "Some") some_ = id;
        }
        if (optional_ >= program_.symbols.size() || none_ == no_symbol || some_ == no_symbol ||
            program_.symbols[optional_].type.arguments.size() != 1)
            throw NirError("the library's Optional enum is not linked for an artifact before NeuraIR 1.21");
        none_ordinal_ = enum_ordinal(program_, none_);
    }

    // A class, an interface or `class` held nil before 1.21; a compiler-made
    // class (a closure's layout) and a primitive reference never did.
    bool nullable(const IrType& type) const {
        if (type.kind == TypeKind::Any) return true;
        if (type.kind != TypeKind::Object || type.symbol >= program_.symbols.size() || is_primitive_reference(type))
            return false;
        const auto& item = program_.symbols[type.symbol];
        if (item.kind != SymbolKind::Class && item.kind != SymbolKind::Interface) return false;
        return item.name.empty() || item.name.front() != '$' || item.name == "$class";
    }

    bool names_nullable(const IrType& type) const {
        if (nullable(type)) return true;
        for (const auto& argument : type.arguments) {
            if (names_nullable(argument)) return true;
        }
        return false;
    }

    bool names_nullable(const IrAttributeValue& value) const {
        if (names_nullable(value.type)) return true;
        for (const auto& item : value.items) {
            if (names_nullable(item)) return true;
        }
        return false;
    }

    void run() {
        // A `using` binding and its token keep the class: acquiring nil
        // failed with the nil-reference trap, as the unwrap of the
        // acquisition does. Only a local of the token's own function is
        // kept, as lowering writes it; every value that reaches a local
        // passes through its initialization or a store, which unwrap.
        const auto own_local = [&](SymbolId id, SymbolId owner) {
            return id < program_.symbols.size() && program_.symbols[id].kind == SymbolKind::Local &&
                   program_.symbols[id].owner == owner;
        };
        const std::function<void(const IrNode&)> resources = [&](const IrNode& node) {
            if (node.op == IrOp::Initialize && node.symbol < program_.symbols.size() &&
                program_.symbols[node.symbol].name.starts_with("$using") && node.operands.size() == 1 &&
                node.operands.front().op == IrOp::Load &&
                own_local(node.symbol, program_.symbols[node.symbol].owner) &&
                own_local(node.operands.front().symbol, program_.symbols[node.symbol].owner)) {
                kept_.insert(node.symbol);
                kept_.insert(node.operands.front().symbol);
            }
            for (const auto* region : {&node.operands, &node.body, &node.alternative}) {
                for (const auto& child : *region) resources(child);
            }
        };
        for (const auto& body : program_.bodies) {
            if (!lifted(body.owner)) continue;
            for (const auto& node : body.instructions) resources(node);
        }
        // The declarations, first: a body reads the types they give.
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            if (!lifted(id) || kept_.contains(id)) continue;
            auto& item = program_.symbols[id];
            for (const auto& attribute : item.attributes) {
                if (attribute.id == AttributeId::ParameterDefault && nullable(item.type))
                    refuse("a nil default of the parameter '" + item.name + "'");
                if (names_nullable(attribute.value))
                    refuse("an attribute of '" + item.name + "' that names a class type");
            }
            if (item.host_binding && names_nullable(item.host_binding->success))
                refuse("the host binding '" + item.name + "'");
            switch (item.kind) {
            case SymbolKind::Field:
            case SymbolKind::Local:
            case SymbolKind::Global:
                item.type = lift(item.type);
                break;
            case SymbolKind::Parameter:
                if (!overriding(item.owner)) item.type = lift(item.type);
                break;
            case SymbolKind::Function:
                if (item.host_binding && names_nullable(item.type))
                    refuse("the host binding '" + item.name + "'");
                if (!overriding(id)) item.type = lift(item.type);
                break;
            case SymbolKind::Variant:
                for (auto& payload : item.payload_types) payload = lift(payload);
                break;
            case SymbolKind::Class:
                // A closure's layout has the type of its function value.
                if (is_function_value(item.type)) item.type = lift(item.type);
                break;
            default:
                break;
            }
        }
        for (const auto& [symbol, type] : program_.pointer_pointees) {
            if (lifted(symbol) && names_nullable(type)) refuse("a pointer to a class type");
        }
        for (const auto& instance : program_.instances) {
            if (!lifted(instance.instance) && !lifted(instance.generic)) continue;
            for (const auto& argument : instance.arguments) {
                if (names_nullable(argument)) refuse("an instance of a generic with a class type argument");
            }
        }
        for (auto& body : program_.bodies) {
            if (!lifted(body.owner)) continue;
            owner_ = body.owner;
            const auto& item = program_.symbols[owner_];
            if (item.kind == SymbolKind::Global || item.kind == SymbolKind::Field) owner_ = item.owner;
            result_ = program_.symbols[body.owner].kind == SymbolKind::Function ? program_.symbols[body.owner].type
                                                                                : IrType{};
            for (auto& node : body.instructions) statement(node);
        }
        for (auto& constant : program_.static_constants) {
            if (!lifted(constant.field)) continue;
            owner_ = no_symbol;
            value(constant.value);
            coerce(constant.value, program_.symbols[constant.field].type);
        }
        // What 1.16 recorded about nil (summaries, narrowing facts) described
        // the references; the optional's own checks replace it.
        std::erase_if(program_.nil_bindings, [&](const IrNilBinding& item) { return lifted(item.binding); });
        std::erase_if(program_.nil_results, [&](const IrNilResult& item) { return lifted(item.function); });
        std::erase_if(program_.non_nil_uses, [&](const auto& item) { return lifted(item.second); });
    }

private:
    bool lifted(SymbolId id) const { return id < lifted_.size() && lifted_[id]; }

    // A method that overrides one the artifact does not declare keeps the
    // signature of the method it overrides.
    bool overriding(SymbolId function) const {
        for (std::size_t count = 0; function < program_.symbols.size() && count < program_.symbols.size(); ++count) {
            const auto overridden = program_.symbols[function].overrides;
            if (overridden == no_symbol) return false;
            if (!lifted(overridden)) return true;
            function = overridden;
        }
        return false;
    }

    IrType optional_of(IrType payload) const {
        auto type = program_.symbols[optional_].type;
        type.arguments = {std::move(payload)};
        return type;
    }

    bool optional(const IrType& type) const {
        return type.kind == TypeKind::Enum && type.symbol == optional_ && type.arguments.size() == 1;
    }

    // The type a value of `type` has after 1.21: the optional of each type
    // that held nil, at every depth.
    IrType lift(const IrType& type) const {
        if (type.kind == TypeKind::Any) refuse("an any");
        auto result = type;
        for (auto& argument : result.arguments) argument = lift(argument);
        return nullable(result) ? optional_of(std::move(result)) : result;
    }

    // The type a symbol's use has: its declared type, with the type
    // parameters `generics` of the declaration's owner given by `arguments`,
    // already lifted.
    IrType declared(const IrType& declaration, const IrType& written, const std::vector<SymbolId>& generics,
                    const std::vector<IrType>& arguments) const {
        return declared(declaration, written, {{&generics, &arguments}});
    }

    // The same with several sets of type parameters: a method's own and its
    // class's, given by the receiver's type arguments. A use whose type
    // stays generic is one inside a generic body; one whose arguments are
    // not known is refused.
    using Substitution = std::vector<std::pair<const std::vector<SymbolId>*, const std::vector<IrType>*>>;
    IrType declared(const IrType& declaration, const IrType& written, const Substitution& substitution) const {
        if (!mentions_type_parameter(declaration)) return declaration;
        auto result = declaration;
        for (const auto& [generics, arguments] : substitution) {
            if (!generics->empty() && generics->size() == arguments->size())
                result = substitute(result, *generics, *arguments);
        }
        if (!mentions_type_parameter(result)) return result;
        if (mentions_type_parameter(written)) return lift(written);
        refuse("a use of a generic declaration whose type arguments are not written (" + written.name + ")");
    }

    static IrType substitute(const IrType& type, const std::vector<SymbolId>& generics,
                             const std::vector<IrType>& arguments) {
        if (type.kind == TypeKind::TypeParameter) {
            for (std::size_t i = 0; i < generics.size(); ++i) {
                if (generics[i] == type.symbol) return arguments[i];
            }
            return type;
        }
        auto result = type;
        for (auto& argument : result.arguments) argument = substitute(argument, generics, arguments);
        return result;
    }

    const std::vector<SymbolId>& generics_of(SymbolId id) const {
        static const std::vector<SymbolId> none;
        return id < program_.symbols.size() ? program_.symbols[id].generics : none;
    }

    bool derives(SymbolId from, SymbolId to, unsigned depth = 0) const {
        if (from == to) return true;
        if (from >= program_.symbols.size() || depth > 64) return false;
        const auto& item = program_.symbols[from];
        if (item.base != no_symbol && derives(item.base, to, depth + 1)) return true;
        for (const auto& interface : item.interfaces) {
            if (derives(interface.symbol, to, depth + 1)) return true;
        }
        return false;
    }

    // Whether the class or interface `from` names `face`, an application of
    // a generic interface, among its own interfaces or those of its bases.
    bool implements(SymbolId from, const IrType& face, unsigned depth = 0) const {
        if (from >= program_.symbols.size() || depth > 64) return false;
        const auto& item = program_.symbols[from];
        for (const auto& interface : item.interfaces) {
            if (interface == face) return true;
            if (interface.arguments.empty() && implements(interface.symbol, face, depth + 1)) return true;
        }
        return item.base != no_symbol && implements(item.base, face, depth + 1);
    }

    // The type arguments of the class that declares `member`, as the
    // receiver's type gives them: its own, or those of the application of
    // a generic interface that the receiver's class implements, as a
    // `Numbers` that implements `Iterable<int>` gives `int` to `iterator()`,
    // when they name no class type.
    std::vector<IrType> receiver_arguments(const IrType& receiver, SymbolId member) const {
        if (member >= program_.symbols.size() || receiver.kind != TypeKind::Object) return receiver.arguments;
        const auto owner = program_.symbols[member].owner;
        if (receiver.symbol == owner || !receiver.arguments.empty()) return receiver.arguments;
        const std::function<std::optional<std::vector<IrType>>(SymbolId, unsigned)> find =
            [&](SymbolId from, unsigned depth) -> std::optional<std::vector<IrType>> {
            if (from >= program_.symbols.size() || depth > 64) return std::nullopt;
            const auto& item = program_.symbols[from];
            for (const auto& interface : item.interfaces) {
                if (interface.symbol == owner) return interface.arguments;
                if (interface.arguments.empty())
                    if (auto found = find(interface.symbol, depth + 1)) return found;
            }
            return item.base != no_symbol ? find(item.base, depth + 1) : std::nullopt;
        };
        auto found = find(receiver.symbol, 0);
        if (!found) return receiver.arguments;
        // An application that names a class type is refused as before: the
        // class's own members keep the class there, so a lifted argument
        // would let an absent value reach them.
        for (const auto& argument : *found) {
            if (names_nullable(argument)) return receiver.arguments;
        }
        // The declaration writes them as the file does; a use reads them lifted.
        for (auto& argument : *found) argument = lift(argument);
        return *found;
    }

    // A value of `actual` where `expected` stands, as the class rules allow.
    // An application of a generic interface is matched as written, when its
    // arguments name no type that held nil.
    bool assignable(const IrType& actual, const IrType& expected) const {
        if (actual == expected) return true;
        if (actual.kind != TypeKind::Object || expected.kind != TypeKind::Object || !nullable(actual) ||
            !nullable(expected))
            return false;
        if (program_.symbols[expected.symbol].name == "$class") return true;
        if (!actual.arguments.empty()) return false;
        if (expected.arguments.empty()) return derives(actual.symbol, expected.symbol);
        for (const auto& argument : expected.arguments) {
            if (names_nullable(argument)) return false;
        }
        return implements(actual.symbol, expected);
    }

    SymbolId hidden(const std::string& name, const IrType& type, const Span& span) {
        if (owner_ == no_symbol) refuse("an unwrap in a static constant");
        IrSymbol local;
        local.kind = SymbolKind::Local;
        local.name = name;
        local.span = span;
        local.owner = owner_;
        local.type = type;
        program_.symbols.push_back(std::move(local));
        return static_cast<SymbolId>(program_.symbols.size() - 1);
    }

    IrNode load(SymbolId local, const Span& span) const {
        auto node = make(IrOp::Load, program_.symbols[local].type, span);
        node.symbol = local;
        return node;
    }

    IrNode initialize(SymbolId local, IrNode value) const {
        auto node = make(IrOp::Initialize, IrType{TypeKind::Void, "void", no_symbol, {}}, value.span);
        node.symbol = local;
        node.operands.push_back(std::move(value));
        return node;
    }

    // `tag(value) == None` or its negation, the presence test lowering writes.
    IrNode presence(IrNode value, bool absent) const {
        const auto span = value.span;
        auto tag = make(IrOp::EnumTag, tag_type, span);
        tag.operands.push_back(std::move(value));
        auto ordinal = make(IrOp::Integer, tag_type, span);
        ordinal.text = std::to_string(none_ordinal_);
        auto test = make(IrOp::Binary, bool_type, span);
        test.text = "==";
        test.operands.push_back(std::move(tag));
        test.operands.push_back(std::move(ordinal));
        if (absent) return test;
        auto negated = make(IrOp::Unary, bool_type, span);
        negated.text = "!";
        negated.operands.push_back(std::move(test));
        return negated;
    }

    IrNode absent(const IrType& type, const Span& span) const {
        auto node = make(IrOp::EnumConstruct, type, span);
        node.symbol = none_;
        return node;
    }

    IrNode present(IrNode value, const IrType& type) const {
        auto node = make(IrOp::EnumConstruct, type, value.span);
        node.symbol = some_;
        node.operands.push_back(std::move(value));
        return node;
    }

    IrNode payload(IrNode value) const {
        auto node = make(IrOp::EnumProject, value.type.arguments.front(), value.span);
        node.symbol = some_;
        node.text = "0";
        node.operands.push_back(std::move(value));
        return node;
    }

    IrNode boolean(bool value, const Span& span) const {
        auto node = make(IrOp::Boolean, bool_type, span);
        node.text = value ? "true" : "false";
        return node;
    }

    // `value as T` on a `T?`: the payload, and the unwrap's trap when absent.
    void unwrap(IrNode& value) {
        const auto type = value.type;
        const auto span = value.span;
        const auto saved = hidden("$unwrap", type, span);
        auto fail = make(IrOp::Fail, IrType{TypeKind::Void, "void", no_symbol, {}}, span);
        fail.text = "absent-optional";
        fail.type_arguments.push_back(type);
        auto check = make(IrOp::Branch, IrType{TypeKind::Void, "void", no_symbol, {}}, span);
        check.operands.push_back(presence(load(saved, span), true));
        check.body.push_back(std::move(fail));
        auto result = make(IrOp::ScopedValue, type.arguments.front(), span);
        result.body.push_back(initialize(saved, std::move(value)));
        result.body.push_back(std::move(check));
        result.body.push_back(payload(load(saved, span)));
        value = std::move(result);
    }

    // A `D?` where a `B?` stands: absent stays absent, a present value is
    // upcast in a new optional.
    void rewrap(IrNode& value, const IrType expected) {
        const auto span = value.span;
        const auto saved = hidden("$optional", value.type, span);
        auto select = make(IrOp::SelectValue, expected, span);
        select.operands.push_back(presence(load(saved, span), true));
        select.body.push_back(absent(expected, span));
        select.alternative.push_back(present(payload(load(saved, span)), expected));
        auto result = make(IrOp::ScopedValue, expected, span);
        result.body.push_back(initialize(saved, std::move(value)));
        result.body.push_back(std::move(select));
        value = std::move(result);
    }

    // Makes `value` a value of `expected`, which differs from its own type
    // at most by the optional of a type that held nil.
    // `expected` is a copy: an unwrap adds a hidden local, which can move a
    // symbol's type that a caller would pass.
    void coerce(IrNode& value, const IrType expected) {
        if (value.type == expected || expected.kind == TypeKind::Void) return;
        const bool has = optional(value.type) && nullable(value.type.arguments.front());
        const bool wants = optional(expected) && nullable(expected.arguments.front());
        if (wants && !has && assignable(value.type, expected.arguments.front())) {
            value = present(std::move(value), expected);
            return;
        }
        if (has && !wants && assignable(value.type.arguments.front(), expected)) {
            unwrap(value);
            return;
        }
        if (has && wants && assignable(value.type.arguments.front(), expected.arguments.front())) {
            rewrap(value, expected);
            return;
        }
        // An upcast where the place keeps its class, as the result of a
        // method that overrides one the artifact does not declare.
        if (!has && !wants && assignable(value.type, expected)) return;
        if (value.type.kind == TypeKind::Tuple && expected.kind == TypeKind::Tuple &&
            value.type.arguments.size() == expected.arguments.size()) {
            // Element by element.
            const auto span = value.span;
            const auto saved = hidden("$tuple", value.type, span);
            auto tuple = make(IrOp::Tuple, expected, span);
            for (std::size_t i = 0; i < expected.arguments.size(); ++i) {
                auto element = make(IrOp::Project, program_.symbols[saved].type.arguments[i], span);
                element.text = std::to_string(i);
                element.operands.push_back(load(saved, span));
                coerce(element, expected.arguments[i]);
                tuple.operands.push_back(std::move(element));
            }
            auto result = make(IrOp::ScopedValue, expected, span);
            result.body.push_back(initialize(saved, std::move(value)));
            result.body.push_back(std::move(tuple));
            value = std::move(result);
            return;
        }
        if (names_nullable(value.type) || names_nullable(expected) || has || wants)
            refuse("a value of type " + describe(value.type) + " where " + describe(expected) + " is expected");
    }

    // The payload of an optional where the operation needs the reference.
    void reference(IrNode& value) {
        if (optional(value.type) && nullable(value.type.arguments.front())) unwrap(value);
    }

    // A condition that tests a reference tests its presence.
    void condition(IrNode& value) {
        if (value.type.kind == TypeKind::Bool) return;
        if (nullable(value.type)) value = present(std::move(value), optional_of(value.type));
        if (optional(value.type) && nullable(value.type.arguments.front())) {
            value = presence(std::move(value), false);
            return;
        }
        refuse("a condition of type " + value.type.name);
    }

    void statements(std::vector<IrNode>& nodes) {
        for (auto& node : nodes) statement(node);
    }

    void statement(IrNode& node) { value(node); }

    // The class that declares `member`, whose type parameters a receiver's
    // type arguments give.
    const std::vector<SymbolId>& class_generics(SymbolId member) const {
        static const std::vector<SymbolId> none;
        if (member >= program_.symbols.size()) return none;
        return generics_of(program_.symbols[member].owner);
    }

    // The arguments of a call of `callee`, from `first` on among the operands.
    void arguments(IrNode& node, SymbolId callee, std::size_t first, const std::vector<IrType>& written,
                   const Substitution& substitution) {
        const auto parameters = callee < program_.symbols.size() ? program_.symbols[callee].parameters
                                                                 : std::vector<SymbolId>{};
        const bool fixed = callee < program_.symbols.size() && program_.symbols[callee].variadic == VariadicKind::None;
        for (std::size_t i = first; i < node.operands.size(); ++i) {
            const auto index = i - first;
            if (fixed && index < parameters.size() && parameters[index] < program_.symbols.size()) {
                const auto parameter = program_.symbols[parameters[index]].type;
                coerce(node.operands[i], declared(parameter, written[i], substitution));
            } else {
                coerce(node.operands[i], lift(written[i]));
            }
        }
    }

    // A comparison of references, `==`, `!=`, `===` or `!==`, with an
    // operand of a type that held nil: a test of presence against nil, and
    // between two references presence first, then the comparison itself.
    bool compare_references(IrNode& node) {
        if (node.op != IrOp::Binary || node.operands.size() != 2) return false;
        const auto& op = node.text;
        if (op != "==" && op != "!=" && op != "===" && op != "!==") return false;
        if (!nullable(node.operands[0].type) && !nullable(node.operands[1].type)) return false;
        const bool negated = op == "!=" || op == "!==";
        for (std::size_t side = 0; side < 2; ++side) {
            if (node.operands[side].op != IrOp::Nil) continue;
            auto other = std::move(node.operands[1 - side]);
            if (other.op == IrOp::Nil) {
                node = boolean(!negated, node.span);
                return true;
            }
            value(other);
            if (!optional(other.type)) {
                if (!nullable(other.type)) refuse("a comparison with nil of type " + other.type.name);
                other = present(std::move(other), optional_of(other.type));
            }
            node = presence(std::move(other), !negated);
            return true;
        }
        value(node.operands[0]);
        value(node.operands[1]);
        const auto& left = node.operands[0].type;
        const auto& right = node.operands[1].type;
        if (!optional(left) && !optional(right)) return true;
        const auto span = node.span;
        for (auto& operand : node.operands) {
            if (!optional(operand.type)) operand = present(std::move(operand), optional_of(operand.type));
        }
        const auto saved_left = hidden("$left", node.operands[0].type, span);
        const auto saved_right = hidden("$right", node.operands[1].type, span);
        auto both = make(IrOp::Binary, bool_type, span);
        both.text = op;
        both.operands.push_back(payload(load(saved_left, span)));
        both.operands.push_back(payload(load(saved_right, span)));
        // Right absent: equal only when the left is absent too.
        auto right_absent = make(IrOp::SelectValue, bool_type, span);
        right_absent.operands.push_back(presence(load(saved_right, span), true));
        right_absent.body.push_back(boolean(negated, span));
        right_absent.alternative.push_back(std::move(both));
        auto left_absent = make(IrOp::SelectValue, bool_type, span);
        left_absent.operands.push_back(presence(load(saved_left, span), true));
        left_absent.body.push_back(presence(load(saved_right, span), !negated));
        left_absent.alternative.push_back(std::move(right_absent));
        auto scoped = make(IrOp::ScopedValue, bool_type, span);
        scoped.body.push_back(initialize(saved_left, std::move(node.operands[0])));
        scoped.body.push_back(initialize(saved_right, std::move(node.operands[1])));
        scoped.body.push_back(std::move(left_absent));
        node = std::move(scoped);
        return true;
    }

    // The last statement of a region that gives a value.
    void result_of(std::vector<IrNode>& region, const IrType type) {
        if (!region.empty()) coerce(region.back(), type);
    }

    void value(IrNode& node) {
        if (node.op == IrOp::Nil) {
            if (!nullable(node.type)) return;
            node = absent(lift(node.type), node.span);
            return;
        }
        if (compare_references(node)) return;
        const auto written = node.type;
        std::vector<IrType> operands;
        operands.reserve(node.operands.size());
        for (const auto& operand : node.operands) operands.push_back(operand.type);
        for (auto& operand : node.operands) value(operand);
        statements(node.body);
        statements(node.alternative);
        // The class an `is` or `as` tests for is a class, not a value of it.
        if (node.op != IrOp::ClassIs && node.op != IrOp::ClassCast) {
            // A type parameter bound to a class cannot be given an optional,
            // and keeping the class would no longer let it hold nil.
            const auto generics = generics_of(node.symbol);
            for (std::size_t i = 0; i < generics.size() && i < node.type_arguments.size(); ++i) {
                const auto& parameter = program_.symbols[generics[i]];
                if (parameter.bound && names_nullable(*parameter.bound) && nullable(node.type_arguments[i]))
                    refuse("the class " + node.type_arguments[i].name + " as the type argument of '" +
                           parameter.name + "', which is bound to a class,");
            }
            for (auto& type : node.type_arguments) type = lift(type);
        }
        const auto valid = [&](SymbolId id) { return id < program_.symbols.size(); };
        switch (node.op) {
        case IrOp::Receiver:
            // A closure's receiver is its function value.
            if (is_function_value(written)) node.type = lift(written);
            break;
        case IrOp::Load:
            if (valid(node.symbol)) node.type = declared(program_.symbols[node.symbol].type, written, Substitution{});
            break;
        case IrOp::Field:
            if (!node.operands.empty()) reference(node.operands.front());
            if (valid(node.symbol) && !node.operands.empty()) {
                const auto receiver = node.operands.front().type.arguments;
                const auto generics = class_generics(node.symbol);
                node.type = declared(program_.symbols[node.symbol].type, written, {{&generics, &receiver}});
            } else if (valid(node.symbol)) {
                node.type = declared(program_.symbols[node.symbol].type, written, Substitution{});
            }
            break;
        case IrOp::Initialize:
            if (!node.operands.empty() && valid(node.symbol)) coerce(node.operands.front(), program_.symbols[node.symbol].type);
            break;
        case IrOp::Store:
            if (node.operands.size() == 2) coerce(node.operands[1], node.operands[0].type);
            break;
        case IrOp::Return:
            if (!node.operands.empty()) coerce(node.operands.front(), result_);
            break;
        case IrOp::Call:
        case IrOp::VirtualCall:
        case IrOp::BaseInitialize:
        case IrOp::Allocate: {
            const bool received = node.op == IrOp::VirtualCall || node.op == IrOp::BaseInitialize;
            if (received && !node.operands.empty()) reference(node.operands.front());
            const auto own = generics_of(node.symbol);
            const auto owner = class_generics(node.symbol);
            // A new object is present; its class's type arguments are lifted.
            if (node.op == IrOp::Allocate) {
                for (auto& argument : node.type.arguments) argument = lift(argument);
            }
            const auto receiver = node.op == IrOp::Allocate ? node.type.arguments
                                  : received && !node.operands.empty() ? receiver_arguments(node.operands.front().type, node.symbol)
                                                                       : std::vector<IrType>{};
            const Substitution substitution{{&own, &node.type_arguments}, {&owner, &receiver}};
            arguments(node, node.symbol, received ? 1 : 0, operands, substitution);
            if (valid(node.symbol) && node.op != IrOp::BaseInitialize && node.op != IrOp::Allocate)
                node.type = declared(program_.symbols[node.symbol].type, written, substitution);
            break;
        }
        case IrOp::Discard:
        case IrOp::Block:
        case IrOp::Break:
        case IrOp::Continue:
        case IrOp::Integer:
        case IrOp::Float:
        case IrOp::String:
        case IrOp::Boolean:
        case IrOp::Cleanup:
        case IrOp::Yield:
        case IrOp::Fail:
        case IrOp::EnumTag:
        case IrOp::ValueEquals:
        case IrOp::ValueHash:
        case IrOp::ValueText:
        case IrOp::Length:
        case IrOp::CollectionVersion:
            break;
        case IrOp::Branch:
            if (!node.operands.empty()) condition(node.operands.front());
            break;
        case IrOp::Loop:
            if (!node.operands.empty()) condition(node.operands.front());
            break;
        case IrOp::Unary:
            if (node.text == "!" && node.operands.size() == 1 && node.operands.front().type.kind != TypeKind::Bool) {
                auto operand = std::move(node.operands.front());
                condition(operand);
                node.operands.front() = std::move(operand);
            }
            break;
        case IrOp::ShortCircuit:
            for (auto& operand : node.operands) condition(operand);
            for (auto& operand : node.body) condition(operand);
            break;
        case IrOp::ScopedValue:
            node.type = lift(written);
            result_of(node.body, node.type);
            break;
        case IrOp::SelectValue:
            if (!node.operands.empty()) condition(node.operands.front());
            node.type = lift(written);
            result_of(node.body, node.type);
            result_of(node.alternative, node.type);
            break;
        case IrOp::Project:
            // The element of the tuple it reads, which a library call gives
            // as the library declares it.
            if (node.operands.size() == 1 && node.operands.front().type.kind == TypeKind::Tuple &&
                !node.text.empty() && std::stoul(node.text) < node.operands.front().type.arguments.size())
                node.type = node.operands.front().type.arguments[std::stoul(node.text)];
            else
                node.type = lift(written);
            break;
        case IrOp::Index:
            if (!node.operands.empty() &&
                (node.operands.front().type.kind == TypeKind::Array || node.operands.front().type.kind == TypeKind::List) &&
                node.operands.front().type.arguments.size() == 1)
                node.type = node.operands.front().type.arguments.front();
            else
                node.type = lift(written);
            break;
        case IrOp::Pending:
        case IrOp::RemoveAt:
            node.type = lift(written);
            break;
        case IrOp::Tuple:
            node.type = lift(written);
            for (std::size_t i = 0; i < node.operands.size() && i < node.type.arguments.size(); ++i)
                coerce(node.operands[i], node.type.arguments[i]);
            break;
        case IrOp::Collection:
        case IrOp::RepeatCollection:
            node.type = lift(written);
            for (std::size_t i = node.op == IrOp::Collection ? 0 : 1;
                 i < node.operands.size() && node.type.arguments.size() == 1; ++i)
                coerce(node.operands[i], node.type.arguments.front());
            break;
        case IrOp::Append:
            if (node.operands.size() == 2 && node.operands[0].type.arguments.size() == 1)
                coerce(node.operands[1], node.operands[0].type.arguments.front());
            break;
        case IrOp::MakeClosure:
        case IrOp::CallClosure:
            node.type = lift(written);
            for (std::size_t i = 0; i < node.operands.size(); ++i) coerce(node.operands[i], lift(operands[i]));
            break;
        case IrOp::EnumConstruct:
            node.type = lift(written);
            if (valid(node.symbol)) {
                const auto payloads = program_.symbols[node.symbol].payload_types;
                const auto generics = generics_of(program_.symbols[node.symbol].owner);
                for (std::size_t i = 0; i < node.operands.size(); ++i) {
                    coerce(node.operands[i], i < payloads.size()
                                                 ? declared(payloads[i], operands[i], generics, node.type.arguments)
                                                 : lift(operands[i]));
                }
            }
            break;
        case IrOp::EnumProject:
            node.type = valid(node.symbol) && !node.text.empty() &&
                                std::stoul(node.text) < program_.symbols[node.symbol].payload_types.size()
                            ? declared(program_.symbols[node.symbol].payload_types[std::stoul(node.text)], written,
                                       generics_of(program_.symbols[node.symbol].owner),
                                       node.operands.empty() ? std::vector<IrType>{} : node.operands.front().type.arguments)
                            : lift(written);
            break;
        case IrOp::ClassHash:
        case IrOp::ClassText:
        case IrOp::Destroy:
            if (!node.operands.empty()) reference(node.operands.front());
            break;
        case IrOp::ClassIs:
            if (!node.operands.empty() && optional(node.operands.front().type)) {
                // `nil is D` is false.
                const auto span = node.span;
                const auto saved = hidden("$optional", node.operands.front().type, span);
                auto test = std::move(node);
                auto initializer = initialize(saved, std::move(test.operands.front()));
                test.operands.front() = payload(load(saved, span));
                auto select = make(IrOp::SelectValue, bool_type, span);
                select.operands.push_back(presence(load(saved, span), true));
                select.body.push_back(boolean(false, span));
                select.alternative.push_back(std::move(test));
                node = make(IrOp::ScopedValue, bool_type, span);
                node.body.push_back(std::move(initializer));
                node.body.push_back(std::move(select));
            }
            break;
        case IrOp::ClassCast:
            if (!node.operands.empty() && optional(node.operands.front().type)) {
                // `nil as D` stays absent.
                const auto span = node.span;
                const auto result = lift(written);
                const auto saved = hidden("$optional", node.operands.front().type, span);
                auto cast = std::move(node);
                auto initializer = initialize(saved, std::move(cast.operands.front()));
                cast.operands.front() = payload(load(saved, span));
                auto select = make(IrOp::SelectValue, result, span);
                select.operands.push_back(presence(load(saved, span), true));
                select.body.push_back(absent(result, span));
                select.alternative.push_back(present(std::move(cast), result));
                node = make(IrOp::ScopedValue, result, span);
                node.body.push_back(std::move(initializer));
                node.body.push_back(std::move(select));
            }
            break;
        default:
            // Text, arithmetic and conversions name no class type; every
            // other operation is refused when it does.
            if (names_nullable(written)) refuse("the operation '" + std::string(ir_op_spelling(node.op)) + "'");
            for (const auto& operand : node.operands) {
                if (names_nullable(operand.type) || optional(operand.type))
                    refuse("the operation '" + std::string(ir_op_spelling(node.op)) + "'");
            }
            break;
        }
    }

    IrProgram& program_;
    const std::vector<bool>& lifted_;
    SymbolId optional_;
    SymbolId none_ = no_symbol;
    SymbolId some_ = no_symbol;
    std::size_t none_ordinal_ = 0;
    SymbolId owner_ = no_symbol;
    IrType result_{};
    std::set<SymbolId> kept_;
};

} // namespace

void lift_nullable_references(IrProgram& program, const std::vector<bool>& lifted, SymbolId optional) {
    Lifter(program, lifted, optional).run();
}

bool names_nullable_references(const IrProgram& program, const std::vector<bool>& lifted) {
    const auto nullable = [&](const auto& self, const IrType& type) -> bool {
        if (type.kind == TypeKind::Any) return true;
        if (type.kind == TypeKind::Object && type.symbol < program.symbols.size() && !is_primitive_reference(type)) {
            const auto& item = program.symbols[type.symbol];
            if ((item.kind == SymbolKind::Class || item.kind == SymbolKind::Interface) &&
                (item.name.empty() || item.name.front() != '$' || item.name == "$class"))
                return true;
        }
        for (const auto& argument : type.arguments) {
            if (self(self, argument)) return true;
        }
        return false;
    };
    for (SymbolId id = 0; id < program.symbols.size() && id < lifted.size(); ++id) {
        if (!lifted[id]) continue;
        const auto& item = program.symbols[id];
        switch (item.kind) {
        case SymbolKind::Field:
        case SymbolKind::Local:
        case SymbolKind::Global:
        case SymbolKind::Parameter:
        case SymbolKind::Function:
            if (nullable(nullable, item.type)) return true;
            break;
        case SymbolKind::Variant:
            for (const auto& payload : item.payload_types) {
                if (nullable(nullable, payload)) return true;
            }
            break;
        default:
            break;
        }
    }
    const std::function<bool(const IrNode&)> visit = [&](const IrNode& node) {
        if (nullable(nullable, node.type)) return true;
        for (const auto& type : node.type_arguments) {
            if (nullable(nullable, type)) return true;
        }
        for (const auto* region : {&node.operands, &node.body, &node.alternative}) {
            for (const auto& child : *region) {
                if (visit(child)) return true;
            }
        }
        return false;
    };
    for (const auto& body : program.bodies) {
        if (body.owner >= lifted.size() || !lifted[body.owner]) continue;
        for (const auto& node : body.instructions) {
            if (visit(node)) return true;
        }
    }
    return false;
}

} // namespace neura
