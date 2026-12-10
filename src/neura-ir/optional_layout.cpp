#include "optional_layout.hpp"

#include "aggregate.hpp"
#include "attributes.hpp"
#include "host_binding.hpp"
#include "reference_storage.hpp"

#include <map>
#include <string>
#include <utility>

namespace neura {
namespace {

IrNode make_node(IrOp op, IrType type, const Span& span) {
    IrNode node;
    node.op = op;
    node.type = std::move(type);
    node.span = span;
    return node;
}

constexpr std::string_view optional_path = "std/core/optional.nra";

// An erased instance: the reference type that represents it and the
// ordinals of its variants, for a tag read from a nil test.
struct Erased {
    IrType payload;
    std::size_t none_ordinal = 0;
    std::size_t some_ordinal = 0;
};


// A class, an interface or `class`: a reference whose absent value is nil.
// A function value's layout, a primitive reference's cell and other
// compiler-made classes ('$' names) are not.
bool one_word_payload(const IrProgram& program, const IrType& type) {
    if (type.kind != TypeKind::Object || type.symbol >= program.symbols.size()) return false;
    const auto& item = program.symbols[type.symbol];
    if (item.kind != SymbolKind::Class && item.kind != SymbolKind::Interface) return false;
    if (!item.name.empty() && item.name.front() == '$') return false;
    return !is_primitive_reference(type);
}

class Eraser {
public:
    explicit Eraser(IrProgram& program) : program_(program) {}

    void run() {
        // Decided on the instances' written arguments, before any type is
        // rewritten: Optional<Optional<C>> has an enum payload and stays.
        for (const auto& instance : program_.instances) {
            if (!is_library_optional(program_, instance.generic) || instance.arguments.size() != 1) continue;
            if (!one_word_payload(program_, instance.arguments.front())) continue;
            Erased erased{instance.arguments.front()};
            for (SymbolId id = instance.instance + 1; id < program_.symbols.size(); ++id) {
                const auto& item = program_.symbols[id];
                if (item.owner != instance.instance || item.kind != SymbolKind::Variant) continue;
                if (item.name == "None") erased.none_ordinal = enum_ordinal(program_, id);
                if (item.name == "Some") erased.some_ordinal = enum_ordinal(program_, id);
            }
            erased_.emplace(instance.instance, std::move(erased));
        }
        program_.one_word_optional_seen = static_cast<SymbolId>(program_.symbols.size());
        if (erased_.empty()) return;
        for (auto& [_, erased] : erased_) erase(erased.payload);
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            auto& item = program_.symbols[id];
            // The erased instance and its variants keep their enum type: no
            // value of it remains, and they stay well formed.
            const bool own = erased_.contains(id) ||
                             (item.kind == SymbolKind::Variant && erased_.contains(item.owner));
            // A declaration whose own type was a one-word C? keeps that fact
            // for tools (the image's OPTN section) once its type is C.
            if (!own && erased(item.type)) program_.one_word_optional_symbols.push_back(id);
            if (!own) erase(item.type);
            if (item.bound) erase(*item.bound);
            for (auto& type : item.payload_types) erase(type);
            for (auto& type : item.interfaces) erase(type);
            for (auto& type : item.additional_bounds) erase(type);
            for_each_attribute_type(item.attributes, [&](IrType& type) { erase(type); });
            if (item.host_binding) erase(item.host_binding->success);
        }
        for (auto& [_, type] : program_.pointer_pointees) erase(type);
        for (auto& body : program_.bodies) nodes(body.instructions);
        for (auto& constant : program_.static_constants) node(constant.value);
    }

private:
    const Erased* erased(const IrType& type) const {
        if (type.kind != TypeKind::Enum) return nullptr;
        const auto found = erased_.find(type.symbol);
        return found == erased_.end() ? nullptr : &found->second;
    }

    void erase(IrType& type) const {
        for (auto& argument : type.arguments) erase(argument);
        if (const auto* found = erased(type)) type = found->payload;
    }

    void nodes(std::vector<IrNode>& items) {
        for (auto& item : items) node(item);
    }

    // `tag(x) == k` and `tag(x) != k` of a one-word optional x, with k one of
    // its variants' ordinals: the presence test `x == nil` or `x != nil`
    // itself, as a written test of a class reference against nil gives.
    bool presence_test(IrNode& item) {
        if (item.op != IrOp::Binary || (item.text != "==" && item.text != "!=") || item.operands.size() != 2)
            return false;
        for (std::size_t side = 0; side < 2; ++side) {
            auto& tag = item.operands[side];
            const auto& ordinal = item.operands[1 - side];
            if (tag.op != IrOp::EnumTag || tag.operands.size() != 1 || ordinal.op != IrOp::Integer) continue;
            const auto* optional = erased(tag.operands.front().type);
            if (!optional) continue;
            const bool none = ordinal.text == std::to_string(optional->none_ordinal);
            if (!none && ordinal.text != std::to_string(optional->some_ordinal)) continue;
            auto reference = std::move(tag.operands.front());
            node(reference);
            const bool absent = none == (item.text == "==");
            item.text = absent ? "==" : "!=";
            auto nil = make_node(IrOp::Nil, reference.type, item.span);
            item.operands.clear();
            item.operands.push_back(std::move(reference));
            item.operands.push_back(std::move(nil));
            return true;
        }
        return false;
    }

    void node(IrNode& item) {
        if (presence_test(item)) return;
        // `!(x == nil)` of such a test is `x != nil`.
        if (item.op == IrOp::Unary && item.text == "!" && item.operands.size() == 1 &&
            presence_test(item.operands.front())) {
            auto test = std::move(item.operands.front());
            test.text = test.text == "==" ? "!=" : "==";
            item = std::move(test);
            return;
        }
        // Decided on the operand's type before it is rewritten.
        const Erased* operand_optional = item.operands.empty() ? nullptr : erased(item.operands.front().type);
        const Erased* own_optional = erased(item.type);
        // The unwrap of a one-word optional traps as a nil reference does
        // (NVR trap reason 7); any other optional's keeps "absent optional
        // value" (reason 8). The reason is fixed here, where the
        // representation is chosen, and the converter only emits it.
        if (item.op == IrOp::Fail && item.text == "absent-optional" && !item.type_arguments.empty() &&
            erased(item.type_arguments.front()))
            item.text = "absent-reference";
        nodes(item.operands);
        nodes(item.body);
        nodes(item.alternative);
        for (auto& type : item.type_arguments) erase(type);
        erase(item.type);
        switch (item.op) {
        case IrOp::EnumConstruct:
            if (!own_optional) break;
            if (item.operands.empty()) {
                // None: the absent reference.
                IrNode nil{};
                nil.op = IrOp::Nil;
                nil.type = item.type;
                nil.span = item.span;
                nil.inline_site = item.inline_site;
                item = std::move(nil);
            } else {
                // Some(x): the reference itself.
                auto payload = std::move(item.operands.front());
                item = std::move(payload);
            }
            break;
        case IrOp::EnumProject:
            if (!operand_optional) break;
            {
                auto payload = std::move(item.operands.front());
                item = std::move(payload);
            }
            break;
        case IrOp::EnumTag:
            if (!operand_optional) break;
            {
                // The tag of a one-word optional: None's ordinal for nil.
                const auto tag_type = item.type;
                auto absent = make_node(IrOp::Binary, IrType{TypeKind::Bool, "bool", no_symbol, {}}, item.span);
                absent.text = "==";
                const auto reference = item.operands.front().type;
                absent.operands.push_back(std::move(item.operands.front()));
                absent.operands.push_back(make_node(IrOp::Nil, reference, item.span));
                auto none = make_node(IrOp::Integer, tag_type, item.span);
                none.text = std::to_string(operand_optional->none_ordinal);
                auto some = make_node(IrOp::Integer, tag_type, item.span);
                some.text = std::to_string(operand_optional->some_ordinal);
                auto select = make_node(IrOp::SelectValue, tag_type, item.span);
                select.inline_site = item.inline_site;
                select.operands.push_back(std::move(absent));
                select.body.push_back(std::move(none));
                select.alternative.push_back(std::move(some));
                item = std::move(select);
            }
            break;
        default:
            break;
        }
    }

    IrProgram& program_;
    std::map<SymbolId, Erased> erased_;
};

} // namespace

bool is_library_optional(const IrProgram& program, SymbolId generic) {
    if (generic >= program.symbols.size()) return false;
    const auto& item = program.symbols[generic];
    if (item.kind != SymbolKind::Enum || item.name != "Optional") return false;
    const auto file = source_file(program, generic);
    return file != no_symbol && program.symbols[file].library_path == optional_path;
}

void erase_reference_optionals(IrProgram& program) {
    Eraser(program).run();
}

std::optional<IrType> library_optional_payload(const IrProgram& program, SymbolId symbol) {
    for (const auto& instance : program.instances) {
        if (instance.instance != symbol) continue;
        if (!is_library_optional(program, instance.generic) || instance.arguments.size() != 1) return std::nullopt;
        return instance.arguments.front();
    }
    return std::nullopt;
}

} // namespace neura
