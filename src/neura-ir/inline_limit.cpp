#include "inline_limit.hpp"
#include "value_record.hpp"

#include <algorithm>
#include <set>
#include <vector>

namespace neura {

namespace {

bool in_template(const IrProgram& program, SymbolId id) {
    for (auto scope = id; scope != no_symbol && scope < program.symbols.size(); scope = program.symbols[scope].owner) {
        const auto& item = program.symbols[scope];
        if (!item.generics.empty() || item.kind == SymbolKind::TypeParameter) return true;
        if (is_static_scope(item)) return false;
    }
    return false;
}

// The first inline value, in a pre-order walk of `type`, whose own word count
// is over the limit. A tuple or enum that holds an oversized one is not itself
// reported: the inner one names the shape that is too large. `walking` holds
// the enums whose payloads the walk is inside. An enum that holds itself
// through a boxed payload is walked once: meeting it again adds nothing, and
// the walk goes on to its other payloads.
const IrType* oversized(ValueLayouts& layouts, const IrProgram& program, const IrType& type,
                        std::set<SymbolId>& walking) {
    for (const auto& part : type.arguments) {
        if (const auto* inner = oversized(layouts, program, part, walking)) return inner;
    }
    if (!layouts.inline_value(type) || layouts.value_words(type) <= max_inline_words) return nullptr;
    if (type.kind == TypeKind::Enum) {
        if (!walking.insert(type.symbol).second) return nullptr;
        for (const auto variant : layouts.variants(type.symbol)) {
            for (const auto& payload : program.symbols[variant].payload_types) {
                if (const auto* inner = oversized(layouts, program, payload, walking)) {
                    walking.erase(type.symbol);
                    return inner;
                }
            }
        }
        walking.erase(type.symbol);
    }
    // A record that holds an oversized component names that component.
    if (type.kind == TypeKind::Record) {
        for (const auto& component : record_component_types(program, type))
            if (const auto* inner = oversized(layouts, program, component, walking)) return inner;
    }
    return &type;
}

// `site`, when given, is where the program instantiated the generic code
// that holds `span`.
void check_type(ValueLayouts& layouts, const IrProgram& program, const IrType& type, const Span& span,
                const Span* site = nullptr) {
    if (type.kind == TypeKind::Void) return;
    std::set<SymbolId> walking;
    const auto* big = oversized(layouts, program, type, walking);
    if (!big) return;
    if (!site) throw inline_limit_diagnostic(program, *big, span);
    auto error = inline_limit_diagnostic(program, *big, *site, "instantiated here");
    error.label(span, "the generic code stores this type inline here");
    throw error;
}

void check_node(ValueLayouts& layouts, const IrProgram& program, const IrNode& node, const Span* site = nullptr) {
    check_type(layouts, program, node.type, node.span, site);
    for (const auto& argument : node.type_arguments) check_type(layouts, program, argument, node.span, site);
    for (const auto* region : {&node.operands, &node.body, &node.alternative}) {
        for (const auto& child : *region) check_node(layouts, program, child, site);
    }
}

// The site that instantiated `id` or the nearest of its owners that is an
// instance, if any.
const Span* instantiation_site(const IrProgram& program, SymbolId id, const std::map<SymbolId, Span>* sites) {
    if (!sites) return nullptr;
    for (auto scope = id; scope != no_symbol && scope < program.symbols.size(); scope = program.symbols[scope].owner)
        if (const auto found = sites->find(scope); found != sites->end()) return &found->second;
    return nullptr;
}

} // namespace

std::string describe_shape(const IrProgram& program, const IrType& type) {
    switch (type.kind) {
    case TypeKind::Table:
        return "table<" + describe_shape(program, type.arguments.front()) + ", " +
               describe_shape(program, type.arguments.back()) + ">";
    case TypeKind::Tuple: {
        std::vector<std::string> parts;
        for (const auto& element : type.arguments) parts.push_back(describe_shape(program, element));
        // As the source spells a tuple: `(A, B)`, and `(A,)` for one element.
        std::string text = "(";
        for (std::size_t i = 0; i < parts.size();) {
            auto run = i;
            while (run < parts.size() && parts[run] == parts[i]) ++run;
            if (i != 0) text += ", ";
            text += parts[i];
            if (run - i > 1) text += " x " + std::to_string(run - i);
            i = run;
        }
        return text + (parts.size() == 1 ? ",)" : ")");
    }
    case TypeKind::Array:
    case TypeKind::List:
        if (type.arguments.size() == 1)
            return type.kind == TypeKind::Array ? describe_shape(program, type.arguments.front()) + "[]"
                                                : "List<" + describe_shape(program, type.arguments.front()) + ">";
        break;
    case TypeKind::Object:
    case TypeKind::Enum:
    case TypeKind::Record:
        if (type.symbol < program.symbols.size()) return program.symbols[type.symbol].name;
        break;
    default:
        break;
    }
    return type.name.empty() ? "value" : type.name;
}

Diagnostic inline_limit_diagnostic(const IrProgram& program, const IrType& type, const Span& span) {
    return inline_limit_diagnostic(program, type, span, "this type is stored inline");
}

Diagnostic inline_limit_diagnostic(const IrProgram& program, const IrType& type, const Span& span,
                                   const std::string& label) {
    const auto shape = describe_shape(program, type);
    const auto words = ValueLayouts(program).value_words(type);
    const auto kind = type.kind == TypeKind::Enum ? "the enum " : type.kind == TypeKind::Record ? "the record " :
                      type.kind == TypeKind::Table ? "the type " : "the tuple ";
    auto error = Diagnostic(span, kind + shape + " has " + std::to_string(words) +
                                      " value words, more than the inline limit of " + std::to_string(max_inline_words))
                     .with_code("E0449");
    error.label(label);
    if (type.kind == TypeKind::Enum)
        error.help("hold the payloads of the largest variants in a class, which is a reference");
    else if (type.kind == TypeKind::Record)
        error.help("hold some of the components in a class, which is a reference; a record is never boxed");
    else if (type.kind == TypeKind::Table)
        error.help("use smaller values or map the keys with a function");
    else
        error.help("hold the elements in a class, which is a reference, or group them in smaller tuples held by a class");
    return error;
}

void check_inline_limit(const IrProgram& program) { check_inline_limit(program, {}); }

void check_inline_limit(const IrProgram& program, const std::map<SymbolId, Span>& instantiated_at) {
    const auto* sites = instantiated_at.empty() ? nullptr : &instantiated_at;
    // A recursive payload is one box word, so a recursive enum counts its
    // boxed payloads as one word each.
    ValueLayouts layouts(program);
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto& item = program.symbols[id];
        switch (item.kind) {
        case SymbolKind::Field:
        case SymbolKind::Parameter:
        case SymbolKind::Local:
        case SymbolKind::Global:
        case SymbolKind::Function:
        case SymbolKind::Variant:
        case SymbolKind::Class:
            break;
        default:
            continue;
        }
        if (in_template(program, id)) continue;
        if (item.kind == SymbolKind::Class) {
            // A record is checked where it is declared, used or not.
            if (record_declaration(program, id))
                check_type(layouts, program, item.type, item.span, instantiation_site(program, id, sites));
            continue;
        }
        const auto* site = instantiation_site(program, id, sites);
        check_type(layouts, program, item.type, item.span, site);
        for (const auto& payload : item.payload_types) check_type(layouts, program, payload, item.span, site);
    }
    for (const auto& body : program.bodies) {
        if (in_template(program, body.owner)) continue;
        const auto* site = instantiation_site(program, body.owner, sites);
        for (const auto& node : body.instructions) check_node(layouts, program, node, site);
    }
}

} // namespace neura
