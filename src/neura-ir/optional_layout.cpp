#include "optional_layout.hpp"

#include "aggregate.hpp"
#include "attributes.hpp"
#include "host_binding.hpp"
#include "integer.hpp"
#include "monitors.hpp"
#include "pointer_safety.hpp"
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


class Eraser {
public:
    explicit Eraser(IrProgram& program) : program_(program) {}

    void run() {
        // Decided on the instances' written arguments, before any type is
        // rewritten: Optional<Optional<C>> has an enum payload and stays.
        for (const auto& instance : program_.instances) {
            if (!is_library_optional(program_, instance.generic) || instance.arguments.size() != 1) continue;
            if (!one_word_optional_payload(program_, instance.arguments.front())) continue;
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
        for (auto& body : program_.bodies) {
            owner_ = body.owner;
            nodes(body.instructions);
        }
        owner_ = no_symbol;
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

    // A region's statements. A projection that is the statement right after
    // its own trap test, `if (t == nil) fail` on the same local, as lowering
    // writes the unwrap `x as C`, is guarded by that test and keeps no
    // second one: nothing runs between the test and the projection.
    void nodes(std::vector<IrNode>& items) {
        for (std::size_t i = 0; i < items.size(); ++i)
            node(items[i], i > 0 ? trap_tested(items[i - 1]) : no_symbol);
    }

    // The local that `statement`, already erased, tests against nil with a
    // trap when it is nil: a Branch on `load L == nil` whose only arm is
    // one Fail.
    SymbolId trap_tested(const IrNode& statement) const {
        if (statement.op != IrOp::Branch || statement.operands.size() != 1 || !statement.alternative.empty() ||
            statement.body.size() != 1 || statement.body.front().op != IrOp::Fail)
            return no_symbol;
        const auto& test = statement.operands.front();
        if (test.op != IrOp::Binary || test.text != "==" || test.operands.size() != 2 ||
            test.operands[1].op != IrOp::Nil)
            return no_symbol;
        return local_load(test.operands[0]);
    }

    SymbolId local_load(const IrNode& value) const {
        if (value.op != IrOp::Load || !value.operands.empty() || !value.body.empty() || !value.alternative.empty() ||
            value.symbol >= program_.symbols.size())
            return no_symbol;
        const auto kind = program_.symbols[value.symbol].kind;
        return kind == SymbolKind::Local || kind == SymbolKind::Parameter ? value.symbol : no_symbol;
    }

    // A local, a parameter or a global, or a field of one or of the
    // receiver: reading it twice in a row gives the same reference.
    static bool place(const IrNode& value) {
        if (!value.body.empty() || !value.alternative.empty()) return false;
        if (value.op == IrOp::Load) return value.operands.empty();
        if (value.op == IrOp::Field && value.operands.size() == 1)
            return value.operands.front().op == IrOp::Receiver || place(value.operands.front());
        return false;
    }

    // The present reference of a one-word optional, `value` already erased:
    // a nil there is the absent value, and reading it traps as the unwrap
    // does, so that no value of a never-absent type is ever nil. The value
    // is held in a constant local, tested, and read:
    //   { let $present = value; if ($present == nil) fail; $present }
    // The local adds no class hook event: the read of `value` is the one
    // the projection had. An owner (a UniquePointer) in a place is tested
    // and read in place instead, `{ if (value == nil) fail; value }`, since
    // copying it to a local would be a use the ownership check refuses.
    // The optimizer's nil proof removes the test where an earlier test of
    // the same unchanging value decides it (nil_proof.hpp).
    IrNode present(IrNode value, const Span& span, std::uint32_t inline_site) {
        const auto type = value.type;
        if (type.kind == TypeKind::Object && pointer_class(program_, type.symbol) == PointerKind::Unique &&
            place(value)) {
            auto test = make_node(IrOp::Binary, IrType{TypeKind::Bool, "bool", no_symbol, {}}, span);
            test.text = "==";
            test.operands.push_back(value);
            test.operands.push_back(make_node(IrOp::Nil, type, span));
            return checked(std::move(test), std::move(value), type, span, inline_site);
        }
        IrSymbol local{};
        local.kind = SymbolKind::Local;
        local.name = "$present";
        local.owner = owner_;
        local.span = span;
        local.type = type;
        local.constant = true;
        const auto id = static_cast<SymbolId>(program_.symbols.size());
        program_.symbols.push_back(std::move(local));

        auto load = make_node(IrOp::Load, type, span);
        load.symbol = id;
        load.inline_site = inline_site;
        auto hold = make_node(IrOp::Initialize, IrType{TypeKind::Void, "void", no_symbol, {}}, span);
        hold.symbol = id;
        hold.operands.push_back(std::move(value));
        auto test = make_node(IrOp::Binary, IrType{TypeKind::Bool, "bool", no_symbol, {}}, span);
        test.text = "==";
        test.operands.push_back(load);
        test.operands.push_back(make_node(IrOp::Nil, type, span));
        auto result = checked(std::move(test), std::move(load), type, span, inline_site);
        result.body.insert(result.body.begin(), std::move(hold));
        result.body.front().inline_site = inline_site;
        return result;
    }

    // `{ if (test) fail; value }`.
    static IrNode checked(IrNode test, IrNode value, const IrType& type, const Span& span, std::uint32_t inline_site) {
        auto fail = make_node(IrOp::Fail, IrType{TypeKind::Void, "void", no_symbol, {}}, span);
        fail.text = "absent-reference";
        fail.type_arguments.push_back(type);
        auto check = make_node(IrOp::Branch, IrType{TypeKind::Void, "void", no_symbol, {}}, span);
        check.operands.push_back(std::move(test));
        check.body.push_back(std::move(fail));
        auto result = make_node(IrOp::ScopedValue, type, span);
        result.inline_site = inline_site;
        check.inline_site = inline_site;
        result.body.push_back(std::move(check));
        result.body.push_back(std::move(value));
        return result;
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
            // k by value, as the verifier reads a literal: its text is not
            // canonical (`00`).
            const auto k = parse_integer_literal(ordinal.text);
            if (!k || k->negative) continue;
            const bool none = k->magnitude == optional->none_ordinal;
            if (!none && k->magnitude != optional->some_ordinal) continue;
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

    void node(IrNode& item, SymbolId trap_tested = no_symbol) {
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
                const bool tested = trap_tested != no_symbol && local_load(payload) == trap_tested;
                item = tested ? std::move(payload) : present(std::move(payload), item.span, item.inline_site);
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
    // The function whose body is being erased, which owns its new locals.
    SymbolId owner_ = no_symbol;
};

} // namespace

// A class, an interface or `class`: a reference whose absent value is nil.
// A function value's layout, a primitive reference's cell and other
// compiler-made classes ('$' names) are not; the umbrella `class` ($class)
// is a written type and is one word like any class.
bool one_word_optional_payload(const IrProgram& program, const IrType& type) {
    if (type.kind != TypeKind::Object || type.symbol >= program.symbols.size()) return false;
    const auto& item = program.symbols[type.symbol];
    if (item.kind != SymbolKind::Class && item.kind != SymbolKind::Interface) return false;
    if (umbrella_class(program, type.symbol)) return true;
    if (!item.name.empty() && item.name.front() == '$') return false;
    return !is_primitive_reference(type);
}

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
