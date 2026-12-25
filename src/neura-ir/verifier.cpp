#include "verifier.hpp"
#include "comparison.hpp"
#include "value_record.hpp"
#include "optional_layout.hpp"
#include "visibility.hpp"

#include "pointer_safety.hpp"
#include "any.hpp"

#include "aggregate.hpp"
#include "attributes.hpp"
#include "conformance.hpp"
#include "conversion.hpp"
#include "control_flow.hpp"
#include "float.hpp"
#include "host_binding.hpp"
#include "scheduler_ops.hpp"
#include "tags.hpp"
#include "nominal.hpp"
#include "module_intrinsics.hpp"
#include "module_contract.hpp"
#include "purity.hpp"
#include "integer.hpp"
#include "ir-optimization/integer_folding.hpp"
#include "reference_storage.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <utility>

namespace neura {
namespace {

std::string_view kind_name(TypeKind kind) {
    switch (kind) {
    case TypeKind::Void: return "void";
    case TypeKind::Bool: return "bool";
    case TypeKind::String: return "string";
    case TypeKind::Integer: return "integer";
    case TypeKind::Float: return "float";
    case TypeKind::Array: return "array";
    case TypeKind::List: return "list";
    case TypeKind::Object: return "object";
    case TypeKind::TypeParameter: return "type parameter";
    case TypeKind::Module: return "module";
    case TypeKind::ModuleHandle: return "module_handle";
    case TypeKind::Enum: return "enum";
    case TypeKind::Callable: return "callable";
    case TypeKind::Tuple: return "tuple";
    case TypeKind::Table: return "table";
    case TypeKind::Any: return "any";
    case TypeKind::Char: return "char";
    case TypeKind::Record: return "record";
    }
    return "<invalid>";
}

std::string describe(const IrType& type) {
    if ((type.kind == TypeKind::Array || type.kind == TypeKind::List) && type.arguments.size() == 1) {
        return type.kind == TypeKind::Array ? describe(type.arguments.front()) + "[" + type.name + "]"
                                            : "List<" + describe(type.arguments.front()) + ">";
    }
    if (is_function_value(type)) {
        std::string result = "func(";
        for (std::size_t i = 0; i + 1 < type.arguments.size(); ++i) {
            result += (i == 0 ? "" : ", ") + describe(type.arguments[i]);
        }
        return result + ") -> " + describe(type.arguments.back());
    }
    if (type.kind == TypeKind::Record && !type.arguments.empty() && anonymous_record_name(type.name)) {
        std::vector<std::string> arguments;
        for (const auto& argument : type.arguments) arguments.push_back(describe(argument));
        return anonymous_record_text(type.name, arguments);
    }
    std::string result = type.name.empty() ? std::string(kind_name(type.kind)) : type.name;
    if (!type.arguments.empty()) {
        result += '<';
        for (std::size_t i = 0; i < type.arguments.size(); ++i) {
            result += (i == 0 ? "" : ", ") + describe(type.arguments[i]);
        }
        result += '>';
    }
    return result;
}

bool is_statement(IrOp op) {
    switch (op) {
    case IrOp::Initialize:
    case IrOp::Store:
    case IrOp::Discard:
    case IrOp::Block:
    case IrOp::Branch:
    case IrOp::Loop:
    case IrOp::Return:
    case IrOp::Break:
    case IrOp::Continue:
    case IrOp::Destroy:
    case IrOp::Fail:
    case IrOp::TrapMessage:
    case IrOp::TaskScope:
    case IrOp::Cleanup:
    case IrOp::Yield:
        return true;
    default:
        return false;
    }
}

// True when `region` holds a return, break, or continue at any depth. A
// loop latch may hold none of them.
bool transfers_control(const std::vector<IrNode>& region) {
    return std::ranges::any_of(region, [](const IrNode& node) {
        return node.op == IrOp::Return || node.op == IrOp::Break || node.op == IrOp::Continue ||
               transfers_control(node.body) || transfers_control(node.alternative);
    });
}

bool is_collection(const IrType& type) {
    return (type.kind == TypeKind::Array || type.kind == TypeKind::List) && type.arguments.size() == 1;
}

// The type a `nil` may have: a class or interface reference. A type
// parameter is not one, whatever its bound: an absent T is written T?, the
// None variant, and a T bounded by a class is as never absent as the class
// (Types.md, Optional types). verify_ir refuses a nil of any other type,
// and require_never_absent_nil refuses one of this type outside an identity
// comparison, so the two checks name the same nils.
bool nil_type(const IrProgram& program, const IrType& type) {
    if (type.kind != TypeKind::Object || is_primitive_reference(type) || type.symbol >= program.symbols.size())
        return false;
    const auto kind = program.symbols[type.symbol].kind;
    return kind == SymbolKind::Class || kind == SymbolKind::Interface;
}

bool prepared_constant(const IrNode& node) {
    const bool comparison = node.text == "==" || node.text == "!=" || node.text == "<" ||
        node.text == "<=" || node.text == ">" || node.text == ">=";
    switch (node.op) {
    case IrOp::Boolean:
    case IrOp::Integer:
    case IrOp::Float:
    case IrOp::String:
    case IrOp::ShortCircuit:
    case IrOp::SelectValue:
    case IrOp::TextEqual:
        break;
    case IrOp::Unary:
        if (node.text != "!" && node.text != "~" && node.type.kind != TypeKind::Float) return false;
        break;
    case IrOp::Binary:
        if (!comparison && node.type.kind != TypeKind::Float) return false;
        break;
    case IrOp::Convert:
        if (node.type.kind != TypeKind::Float) return false;
        break;
    default:
        return false;
    }
    return std::ranges::all_of(node.operands, prepared_constant) &&
        std::ranges::all_of(node.body, prepared_constant) &&
        std::ranges::all_of(node.alternative, prepared_constant);
}

class Verifier {
public:
    // The bodies of `aside` are not in the program for now.
    explicit Verifier(const IrProgram& program, const std::set<SymbolId>& aside = {})
        : program_(program), aside_(aside), initialized_(program.symbols.size(), false), chains_(program),
          function_values_(program.symbols.size(), false) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id)
            if (program.symbols[id].kind == SymbolKind::Function && program.symbols[id].name == "$invoke")
                invokes_.emplace(program.symbols[id].owner, id);
        for (const auto& item : program.instances)
            if (item.generic == no_symbol && item.instance < function_values_.size()) function_values_[item.instance] = true;
    }

    std::vector<VerificationIssue> run() {
        if (!acyclic_links()) return std::move(issues_);
        check_symbols();
        if (issues_.empty() && !program_.records_erased) check_modules();
        check_bodies();
        check_static_constants();
        if (issues_.empty() && !program_.records_erased) check_parameterized_state();
        return std::move(issues_);
    }

private:
    struct Context {
        SymbolId owner = no_symbol;
        SymbolId function = no_symbol;
        unsigned loops = 0;
        bool scoped_value = false;
        // Enclosing TaskScope statements of this body.
        unsigned task_scopes = 0;
        // Cleanups registered before this point in the enclosing blocks,
        // and whether the region is a Cleanup's return list, where Pending
        // may appear (docs/design/Lifetime030.md).
        unsigned cleanups = 0;
        bool return_list = false;
        bool cleanup_list = false;
    };

    // The suspension indexes of the body being checked, in written order.
    std::vector<std::uint64_t> yields_;

    // The body's endpoint budget wrapper (endpoint_budget_wrapper), if any.
    const IrNode* endpoint_budget_ = nullptr;

    // The any tag tests that select the regions being checked: a constant
    // local of type any and the tag its AnyTag equals (AnyUnpack).
    std::vector<std::pair<SymbolId, std::uint32_t>> any_tags_;

    // The value of a tag constant: an Integer node of a specified integer
    // type, read by value, never by its spelling, so `1`, `01` and `1s32`
    // are one tag and `-0` is 0. A negative value or any other node is no
    // tag, and the test it is in proves nothing.
    static std::optional<std::uint64_t> tag_constant(const IrNode& constant) {
        const auto value = optimization::integer_constant(constant);
        if (!value) return std::nullopt;
        if (!value->format.is_signed) return value->unsigned_value;
        if (value->signed_value < 0) return std::nullopt;
        return static_cast<std::uint64_t>(value->signed_value);
    }
    // Whether each borrow box layout seen holds a record (record_borrow).
    mutable std::map<SymbolId, bool> record_borrows_;

    // `AnyTag(load L) == k` or `k == AnyTag(load L)` for a constant local L
    // that keeps one value while it is in scope: not a deferred `last`
    // binding, which receives its value by stores this verifier does not
    // count, so one could replace the value the test saw.
    std::optional<std::pair<SymbolId, std::uint32_t>> tag_fact(const IrNode& condition) const {
        if (condition.op != IrOp::Binary || condition.text != "==" || condition.operands.size() != 2) return std::nullopt;
        for (std::size_t i = 0; i < 2; ++i) {
            const auto& tag = condition.operands[i];
            const auto& constant = condition.operands[1 - i];
            if (tag.op != IrOp::AnyTag || tag.operands.size() != 1 || constant.op != IrOp::Integer) continue;
            const auto& load = tag.operands.front();
            if (load.op != IrOp::Load || !load.operands.empty() || !valid(load.symbol) ||
                symbol(load.symbol).kind != SymbolKind::Local || !symbol(load.symbol).constant ||
                deferred_binding(symbol(load.symbol)))
                continue;
            const auto value = tag_constant(constant);
            if (!value || *value > std::numeric_limits<std::uint32_t>::max()) continue;
            return std::pair{load.symbol, static_cast<std::uint32_t>(*value)};
        }
        return std::nullopt;
    }

    // The enum tag tests that select the code being checked: a stable
    // constant local and the ordinal its tag equals there (EnumProject).
    std::vector<std::pair<SymbolId, std::uint64_t>> enum_tags_;
    // Constant locals that hold the tag of a stable constant local, and
    // those initialized with a copy of one, by the local they copy.
    std::map<SymbolId, SymbolId> tag_locals_;
    std::map<SymbolId, SymbolId> copies_;

    SymbolId copied(SymbolId local) const {
        for (auto found = copies_.find(local); found != copies_.end(); found = copies_.find(local))
            local = found->second;
        return local;
    }
    std::map<SymbolId, std::vector<std::uint64_t>> enum_ordinals_;
    std::map<SymbolId, bool> guarded_enums_;
    std::map<SymbolId, std::uint64_t> variant_ordinals_;

    bool stable_local(const IrNode& load) const {
        return load.op == IrOp::Load && load.operands.empty() && valid(load.symbol) &&
               symbol(load.symbol).kind == SymbolKind::Local && symbol(load.symbol).constant &&
               !deferred_binding(symbol(load.symbol));
    }

    const std::vector<std::uint64_t>& ordinals_of(SymbolId enumeration) {
        auto found = enum_ordinals_.find(enumeration);
        if (found != enum_ordinals_.end()) return found->second;
        std::vector<std::uint64_t> result;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id)
            if (program_.symbols[id].kind == SymbolKind::Variant && program_.symbols[id].owner == enumeration)
                result.push_back(result.size());
        return enum_ordinals_.emplace(enumeration, std::move(result)).first->second;
    }

    std::uint64_t ordinal_of(SymbolId variant) {
        const auto [found, added] = variant_ordinals_.try_emplace(variant, 0);
        if (added) found->second = static_cast<std::uint64_t>(enum_ordinal(program_, variant));
        return found->second;
    }

    // Whether a projection of the enum must be selected by a test of its
    // tag: two or more of its variants have a payload, whose words may
    // share positions. With one, a projection reads only that variant's own
    // words.
    bool guarded_enum(SymbolId enumeration) {
        auto found = guarded_enums_.find(enumeration);
        if (found != guarded_enums_.end()) return found->second;
        std::size_t carrying = 0;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id)
            if (program_.symbols[id].kind == SymbolKind::Variant && program_.symbols[id].owner == enumeration &&
                !program_.symbols[id].payload_types.empty())
                ++carrying;
        return guarded_enums_.emplace(enumeration, carrying >= 2).first->second;
    }

    // What `condition` being `when_true` says of a tag: `EnumTag(load L) == k`
    // or `!= k`, either way round, or the same of a constant local that
    // holds that tag. A tag that differs from k names a variant only in an
    // enum of two variants.
    std::optional<std::pair<SymbolId, std::uint64_t>> enum_fact(const IrNode& condition, bool when_true) {
        if (condition.op != IrOp::Binary || (condition.text != "==" && condition.text != "!=") ||
            condition.operands.size() != 2)
            return std::nullopt;
        for (std::size_t i = 0; i < 2; ++i) {
            const auto& tag = condition.operands[i];
            const auto& constant = condition.operands[1 - i];
            if (constant.op != IrOp::Integer) continue;
            SymbolId subject = no_symbol;
            if (tag.op == IrOp::EnumTag && tag.operands.size() == 1 && stable_local(tag.operands.front()))
                subject = copied(tag.operands.front().symbol);
            else if (stable_local(tag) && tag_locals_.contains(tag.symbol))
                subject = tag_locals_.at(tag.symbol);
            if (subject == no_symbol || symbol(subject).type.kind != TypeKind::Enum) continue;
            const auto known = tag_constant(constant);
            if (!known) continue;
            const auto value = *known;
            if ((condition.text == "==") == when_true) return std::pair{subject, value};
            const auto& ordinals = ordinals_of(symbol(subject).type.symbol);
            if (ordinals.size() == 2 && std::ranges::find(ordinals, value) != ordinals.end())
                return std::pair{subject, ordinals[0] == value ? ordinals[1] : ordinals[0]};
            return std::nullopt;
        }
        return std::nullopt;
    }

    static bool ends_abruptly(const std::vector<IrNode>& region) {
        if (region.empty()) return false;
        const auto op = region.back().op;
        return op == IrOp::Return || op == IrOp::Break || op == IrOp::Continue || op == IrOp::TrapMessage ||
               op == IrOp::Fail;
    }

    // What a statement of a region proves for the statements after it: a
    // branch that leaves the region when its condition holds, and a
    // constant local that holds a tag.
    void after_statement(const IrNode& node) {
        if (node.op == IrOp::Initialize && valid(node.symbol) && node.operands.size() == 1 &&
            stable_local(node.operands.front()) && symbol(node.symbol).kind == SymbolKind::Local &&
            symbol(node.symbol).constant && !deferred_binding(symbol(node.symbol)) &&
            symbol(node.symbol).type == node.operands.front().type)
            copies_[node.symbol] = copied(node.operands.front().symbol);
        if (node.op == IrOp::Initialize && valid(node.symbol) && node.operands.size() == 1 &&
            node.operands.front().op == IrOp::EnumTag && node.operands.front().operands.size() == 1 &&
            stable_local(node.operands.front().operands.front()) && symbol(node.symbol).kind == SymbolKind::Local &&
            symbol(node.symbol).constant && !deferred_binding(symbol(node.symbol)))
            tag_locals_[node.symbol] = copied(node.operands.front().operands.front().symbol);
        if (node.op == IrOp::Branch && node.operands.size() == 1 && node.alternative.empty() &&
            ends_abruptly(node.body))
            if (const auto fact = enum_fact(node.operands.front(), false)) enum_tags_.push_back(*fact);
    }

    // The BaseInitialize the body being checked starts with, if it is a
    // constructor of a derived class.
    const IrNode* base_start_ = nullptr;
    // Each class's `$invoke`.
    std::map<SymbolId, SymbolId> invokes_;

    const IrProgram& program_;
    const std::set<SymbolId> aside_;
    std::vector<VerificationIssue> issues_;
    std::vector<std::vector<SymbolId>> scopes_;
    std::vector<bool> initialized_;
    ConstructorChains chains_;
    // The classes of function values' types, by symbol id: those that
    // specialization records in IrProgram::instances with no generic.
    std::vector<bool> function_values_;
    // The payload of each instance of the library Optional, made on first use.
    std::optional<std::map<SymbolId, IrType>> optional_instances_;

    // The payload of an optional type `T?`, before or after specialization.
    std::optional<IrType> optional_payload(const IrType& type) {
        if (type.kind != TypeKind::Enum || !valid(type.symbol)) return std::nullopt;
        if (is_library_optional(program_, type.symbol))
            return type.arguments.size() == 1 ? std::optional<IrType>(type.arguments.front()) : std::nullopt;
        if (!optional_instances_) {
            optional_instances_.emplace();
            for (const auto& instance : program_.instances)
                if (instance.arguments.size() == 1 && is_library_optional(program_, instance.generic))
                    optional_instances_->emplace(instance.instance, instance.arguments.front());
        }
        const auto found = optional_instances_->find(type.symbol);
        return found == optional_instances_->end() ? std::nullopt : std::optional<IrType>(found->second);
    }

    bool valid(SymbolId id) const { return id < program_.symbols.size(); }
    const IrSymbol& symbol(SymbolId id) const { return program_.symbols[id]; }

    // NVR 1.13 (docs/runtime/NVR.md, Soft pointer cells): the runtime writes
    // nil to field 0 of a registered soft cell and false to fields 1 and 2, so
    // the cell's class has exactly three instance fields, its own and its
    // bases': an optional of a class or interface reference, which holds nil
    // when absent, and two bools. Before the one-word erasure, which a `.nir`
    // always is (the file holds IR as lowered), field 0 is written `C?`; after
    // it, field 0 is a `C` that the erasure recorded as one of its `C?`, never
    // a `C` declared never absent.
    bool soft_cell_shape(const IrType& type) const {
        if (type.symbol >= program_.symbols.size() || symbol(type.symbol).kind != SymbolKind::Class) return false;
        std::vector<SymbolId> chain;
        std::set<SymbolId> seen;
        for (auto scope = type.symbol; scope < program_.symbols.size() && seen.insert(scope).second;
             scope = symbol(scope).base)
            chain.push_back(scope);
        std::vector<SymbolId> fields;
        for (auto scope = chain.rbegin(); scope != chain.rend(); ++scope)
            for (SymbolId id = 0; id < program_.symbols.size(); ++id)
                if (symbol(id).kind == SymbolKind::Field && symbol(id).owner == *scope) fields.push_back(id);
        if (fields.size() != 3) return false;
        const auto reference_word = [&](const IrType& field) {
            if (field.kind == TypeKind::Object)
                return program_.one_word_optional_seen != no_symbol && fields[0] < program_.one_word_optional_seen &&
                       std::ranges::binary_search(program_.one_word_optional_symbols, fields[0]) &&
                       one_word_optional_payload(program_, field);
            if (field.kind != TypeKind::Enum) return false;
            std::optional<IrType> payload;
            if (is_library_optional(program_, field.symbol) && field.arguments.size() == 1)
                payload = field.arguments.front();
            else
                payload = library_optional_payload(program_, field.symbol);
            return payload && payload->kind == TypeKind::Object && one_word_optional_payload(program_, *payload);
        };
        return reference_word(symbol(fields[0]).type) && symbol(fields[1]).type.kind == TypeKind::Bool &&
               symbol(fields[2]).type.kind == TypeKind::Bool;
    }

    void report(const Span& span, std::string message) {
        issues_.push_back({span, std::move(message)});
    }

    std::string name(SymbolId id) const {
        return "%" + std::to_string(id) + (valid(id) ? " '" + symbol(id).name + "'" : "");
    }

    // The file of a borrow box names what it borrows; a box of a type
    // parameter's `&T` adds a number, since two parameters may share a name.
    static bool reference_file(const std::string& file, const IrType& type) {
        const auto named = "<reference:" + type.name.substr(1);
        if (file == named + ">") return true;
        if (!file.starts_with(named + " ") || !file.ends_with(">") || file.size() <= named.size() + 2) return false;
        const auto number = std::string_view(file).substr(named.size() + 1, file.size() - named.size() - 2);
        return std::ranges::all_of(number, [](char c) { return c >= '0' && c <= '9'; });
    }

#include "verify_modules.inc"

    void check_type_references(const IrType& type, const Span& span, bool source_type = false,
                               bool closure_argument = false) {
        if (type.symbol != no_symbol && !valid(type.symbol)) {
            report(span, "type " + describe(type) + " refers to missing symbol %" +
                         std::to_string(type.symbol));
        }
        if (is_primitive_reference(type) &&
            (!valid(type.symbol) || symbol(type.symbol).kind != SymbolKind::Class ||
             symbol(type.symbol).name != "$reference" || type.arguments.size() > 1 ||
             // In generic code a borrow's type carries its referent.
             symbol(type.symbol).type != IrType{type.kind, type.name, type.symbol, {}} ||
             !valid(symbol(type.symbol).owner) || symbol(symbol(type.symbol).owner).kind != SymbolKind::File ||
             !reference_file(symbol(symbol(type.symbol).owner).name, type))) {
            report(span, "a primitive reference must name its compiler-provided layout");
        }
        if (!program_.records_erased && type.kind == TypeKind::TypeParameter)
            check_projection(type, span, source_type, closure_argument);
        if (type.kind == TypeKind::ModuleHandle &&
            (!module_scope(type.symbol) || !symbol(type.symbol).generics.empty() || !type.arguments.empty() ||
             type.name != "module<" + symbol(type.symbol).name + ">"))
            report(span, "a module handle must name a module contract");
        if (type.kind == TypeKind::Module && !valid(type.symbol))
            report(span, "a module type must name a module");
        if (type.kind == TypeKind::Module && valid(type.symbol)) {
            const auto& contract = symbol(type.symbol);
            if (contract.kind != SymbolKind::Module || type.arguments.size() != contract.generics.size())
                report(span, "a module type requires its module arguments");
            else for (std::size_t i = 0; i < type.arguments.size(); ++i) {
                const auto parameter = contract.generics[i];
                if (!module_parameter(program_, parameter) || incomplete_modules_.contains(type.arguments[i].symbol) ||
                    !satisfies_bound(program_, type.arguments[i], *symbol(parameter).bound))
                    report(span, "a module argument does not satisfy the parameter's contract");
            }
        }
        if (type.kind == TypeKind::Table) {
            if (type.symbol != no_symbol || type.name != "table" || type.arguments.size() != 2) {
                report(span, "a table must have a key type, a value type and no symbol");
            } else {
                const auto& key = type.arguments.front();
                const auto& value = type.arguments.back();
                const IrType boolean{TypeKind::Bool, "bool", no_symbol, {}};
                if (key != boolean && (key.kind != TypeKind::Enum || !key.arguments.empty() ||
                                        !valid(key.symbol) || !symbol(key.symbol).generics.empty()))
                    report(span, "a table key must be bool or a non-generic enum");
                if (value.kind == TypeKind::Void || value.kind == TypeKind::Module || is_primitive_reference(value) ||
                    (value.kind == TypeKind::Callable && !is_function_value(value)))
                    report(span, "a table must hold a value type");
            }
        }
        if (type.kind == TypeKind::Array && !type.name.empty() &&
            (type.name.find_first_not_of("0123456789") != std::string::npos ||
             (type.name.size() > 1 && type.name.front() == '0') || type.name.size() > 10 ||
             (type.name.size() == 10 && type.name > "2147483647")))
            report(span, "invalid fixed array length");
        if (type.kind == TypeKind::Tuple &&
            (type.symbol != no_symbol || !type.name.empty() || type.arguments.empty() ||
             std::ranges::any_of(type.arguments, [](const IrType& element) {
                 return element.kind == TypeKind::Void || element.kind == TypeKind::Module ||
                        (element.kind == TypeKind::Callable && !is_function_value(element));
             }))) {
            report(span, "a tuple must have one or more value types and no symbol");
        }
        if (type.kind == TypeKind::Callable && (!type.arguments.empty() || type.name == "func") &&
            (!is_function_value(type) || type.name != "func" ||
             std::ranges::any_of(type.arguments.begin(), type.arguments.end() - 1,
                                 [](const IrType& part) { return part.kind == TypeKind::Void; }))) {
            report(span, "a function type requires a result and non-void parameters");
        }
        if (type.kind == TypeKind::Enum &&
            (!valid(type.symbol) || symbol(type.symbol).kind != SymbolKind::Enum ||
             type.arguments.size() != symbol(type.symbol).generics.size())) {
            report(span, "an enum type must name an enum declaration with its type arguments");
        }
        // A record type names a record declaration with its type arguments.
        if (type.kind == TypeKind::Record &&
            (!record_declaration(program_, type.symbol) ||
             type.arguments.size() != symbol(type.symbol).generics.size())) {
            report(span, "a record type must name a record declaration with its type arguments");
        }
        // A record borrow is the type of a parameter (check_symbols), so it
        // is no part of another type but a function value's parameter.
        if (!program_.records_erased && nested_record_borrow(type)) {
            report(span, "the type " + describe(type) + " holds a record borrow, which only a parameter may have");
            return;
        }
        for (const auto& argument : type.arguments) {
            check_type_references(argument, span, source_type);
        }
    }

    bool assignable(const IrType& actual, const IrType& expected) const {
        return nominal_assignable(program_, actual, expected);
    }

    bool class_reference(const IrType& type, unsigned depth = 0) const {
        return (type.kind == TypeKind::Object && !is_primitive_reference(type) && valid(type.symbol) &&
                class_or_interface(symbol(type.symbol).kind)) ||
            (type.kind == TypeKind::TypeParameter && depth < 8 && valid(type.symbol) &&
             symbol(type.symbol).bound && class_reference(*symbol(type.symbol).bound, depth + 1));
    }

    void require_assignable(const IrType& actual, const IrType& expected, const Span& span,
                            std::string_view role) {
        if (!assignable(actual, expected)) {
            report(span, std::string(role) + " has type " + describe(actual) + ", expected " +
                         describe(expected));
        } else if (!program_.records_erased && record_borrow(actual) && !is_primitive_reference(expected)) {
            // The box derives from the root class; held as one, it would
            // outlive the call.
            report(span, std::string(role) + " is given as " + describe(expected) + " but has the type " +
                             describe(actual) + ", a record borrow, which only a parameter may have");
        }
    }

    // Whether `cls` is the class of a function value's type, which
    // specialization makes and records (IrProgram::instances, no generic).
    bool function_value_class(SymbolId cls) const { return valid(cls) && function_values_[cls]; }

    // A closure environment (Lowering::closure_layout) has no base until
    // specialization makes it its function type's class, and only a closure
    // construction makes one: the converter turns an allocation of a class
    // with this name into a closure, which with nothing captured runs no
    // constructor.
    static bool closure_environment(const IrSymbol& item) {
        return item.kind == SymbolKind::Class && item.name.starts_with("$closure");
    }

    void check_symbols() {
        // A function value's body is its class's `$invoke`: specialization
        // makes the first one the override that runs, and the task-safety
        // analysis reads one by name, so a class has at most one.
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& entry = symbol(id);
            if (entry.kind != SymbolKind::Function || entry.name != "$invoke") continue;
            if (const auto first = invokes_.find(entry.owner); first != invokes_.end() && first->second != id) {
                report(entry.span, "the class " + name(entry.owner) + " has a second '$invoke', " + name(id) +
                                       ", besides " + name(first->second));
            }
        }
        // The root class: the base of every class that names no other. The
        // verifier, the visibility rule and the converter know it by its
        // name, which is therefore the name of at most one symbol: a class
        // with no owner and no base, as lowering makes it (root_class).
        bool root = false;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& entry = symbol(id);
            if (entry.name != "$class") continue;
            if (root || entry.kind != SymbolKind::Class || entry.owner != no_symbol || entry.base != no_symbol)
                report(entry.span, "the symbol " + name(id) +
                                       " is named as the root class but is not the one class with no owner and no base");
            root = true;
        }
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& entry = symbol(id);
            if (entry.kind == SymbolKind::Class && valid(entry.base) && closure_environment(symbol(entry.base)))
                report(entry.span, "the class " + name(id) + " extends the closure environment " + name(entry.base));
            if (closure_environment(entry) && entry.base != no_symbol && !function_value_class(entry.base))
                report(entry.span, "the closure environment " + name(id) + " extends " + name(entry.base) +
                                       ", not the class of its function type");
            if (is_static_scope(entry) &&
                (!valid(entry.owner) || !class_or_interface(symbol(entry.owner).kind) ||
                 entry.type.kind != TypeKind::Module || entry.type.symbol != id || !entry.generics.empty())) {
                report(entry.span, "a static scope must be a non-generic module owned by a class or interface");
            }
            if (is_static_initializer(entry) &&
                (!valid(entry.owner) || !is_static_scope(symbol(entry.owner)) || entry.external ||
                 !entry.has_body || entry.exported || entry.type.kind != TypeKind::Void ||
                 !entry.generics.empty() || !entry.parameters.empty())) {
                report(entry.span, "a class initializer must be a private receiver-free void function");
            }
            for (const auto& [label, reference] : {std::pair{"owner", entry.owner},
                                                  std::pair{"base", entry.base},
                                                  std::pair{"overrides", entry.overrides}}) {
                if (reference != no_symbol && !valid(reference)) {
                    report(entry.span, "symbol " + name(id) + " has missing " + label + " %" +
                                       std::to_string(reference));
                }
            }
            for (const auto parameter : entry.parameters) {
                if (!valid(parameter) || symbol(parameter).kind != SymbolKind::Parameter ||
                    symbol(parameter).owner != id) {
                    report(entry.span, "symbol " + name(id) + " lists " + name(parameter) +
                                       " as a parameter it does not own");
                }
            }
            if (entry.variadic != VariadicKind::None &&
                (entry.kind != SymbolKind::Function || entry.parameters.empty() ||
                 !valid(entry.parameters.back()) || symbol(entry.parameters.back()).type.kind != TypeKind::Array ||
                 !is_collection(symbol(entry.parameters.back()).type))) {
                report(entry.span, "a variadic function needs a packed array parameter");
            }
            if (entry.overload_group != no_symbol &&
                (entry.kind != SymbolKind::Function || entry.overload_group == id ||
                 !valid(entry.overload_group) || symbol(entry.overload_group).kind != SymbolKind::Function ||
                 symbol(entry.overload_group).owner != entry.owner ||
                 symbol(entry.overload_group).overload_group != no_symbol)) {
                report(entry.span, "invalid overload group reference");
            }
            if (entry.singleton_instance != no_symbol &&
                (entry.kind != SymbolKind::Class || !valid(entry.singleton_instance) ||
                 symbol(entry.singleton_instance).kind != SymbolKind::Global ||
                 symbol(entry.singleton_instance).owner != entry.owner ||
                 !symbol(entry.singleton_instance).constant ||
                 symbol(entry.singleton_instance).type != entry.type)) {
                report(entry.span, "invalid singleton instance reference");
            }
            for (const auto generic : entry.generics) {
                if (!valid(generic) || symbol(generic).kind != SymbolKind::TypeParameter) {
                    report(entry.span, "symbol " + name(id) + " lists " + name(generic) +
                                       " as a type parameter");
                }
            }
            if (!entry.attributes.empty()) check_attributes(id, entry);
            check_type_references(entry.type, entry.span);
            // A record is borrowed only by a parameter (Types.md, Records):
            // no field, of a class, a record or a closure's captures, no
            // global, result or payload holds the box, and a local only as
            // a compiler temporary. A type that holds one nested is refused
            // wherever it is written (check_type_references). Later stages
            // store a borrowed field in a box of its own, so this holds for
            // IR as lowered, before records are erased.
            if (!program_.records_erased && entry.kind != SymbolKind::Parameter && entry.kind != SymbolKind::Class &&
                entry.kind != SymbolKind::TypeParameter && entry.kind != SymbolKind::Alias &&
                record_borrow(entry.type) && !(entry.kind == SymbolKind::Local && borrow_temporary(id))) {
                const auto* kind = entry.kind == SymbolKind::Field    ? "field "
                                   : entry.kind == SymbolKind::Global ? "global "
                                   : entry.kind == SymbolKind::Local  ? "local "
                                                                      : "symbol ";
                report(entry.span, (entry.kind == SymbolKind::Function ? "function " + name(id) + " returns "
                                                                       : kind + name(id) + " has the type ") +
                                       describe(entry.type) + ", a record borrow, which only a parameter may have");
            }
            if (!program_.records_erased)
                for (const auto& payload : entry.payload_types)
                    if (record_borrow(payload))
                        report(entry.span, "variant " + name(id) + " has the payload " + describe(payload) +
                                               ", a record borrow, which only a parameter may have");
            // A constructor runs only on a new object (ObjectLifecycle.md):
            // the `last` fields it stores keep their value after it. A
            // class's dispatch is by name (dispatch.hpp), so a call reaches
            // a constructor only through an override link, an attribute or
            // an interface requirement named `init`; none is in lowered IR.
            if (!program_.records_erased) check_constructor_links(id, entry);
            if (entry.bound) {
                check_type_references(*entry.bound, entry.span);
            }
            if (!entry.additional_bounds.empty() &&
                (entry.kind != SymbolKind::TypeParameter || !entry.bound)) {
                report(entry.span, "additional bounds require a bounded type parameter");
            }
            for (const auto& bound : entry.additional_bounds) {
                check_type_references(bound, entry.span);
                if (bound.kind != TypeKind::Object) report(entry.span, "a bound requires a class or interface");
            }
            if (!entry.interfaces.empty() && !class_or_interface(entry.kind)) {
                report(entry.span, "only classes and interfaces can have interface bases");
            }
            for (const auto& interface : entry.interfaces) {
                check_type_references(interface, entry.span);
                if (interface.kind != TypeKind::Object || !valid(interface.symbol) ||
                    symbol(interface.symbol).kind != SymbolKind::Interface ||
                    symbol(interface.symbol).generics.size() != interface.arguments.size()) {
                    report(entry.span, "interface base must refer to an interface");
                    continue;
                }
                const auto views = nominal_views(program_, interface);
                if (std::ranges::find(views, id, &IrType::symbol) != views.end()) {
                    report(entry.span, "cyclic interface inheritance");
                }
            }
            if (entry.kind == SymbolKind::Variant &&
                (!valid(entry.owner) || symbol(entry.owner).kind != SymbolKind::Enum ||
                 entry.type.kind != TypeKind::Enum || entry.type.symbol != entry.owner)) {
                report(entry.span, "a variant must belong to its enum type");
            }
            if (!entry.payload_types.empty() && entry.kind != SymbolKind::Variant) {
                report(entry.span, "only enum variants can declare payload fields");
            }
            for (const auto& payload : entry.payload_types) {
                check_type_references(payload, entry.span);
                if (payload.kind == TypeKind::Void || payload.kind == TypeKind::Module ||
                    (payload.kind == TypeKind::Callable && !is_function_value(payload))) {
                    report(entry.span, "an enum payload needs a value type");
                }
            }
            if (!entry.library_path.empty() &&
                (entry.kind != SymbolKind::File || !entry.library_path.starts_with("std/") ||
                 !entry.library_path.ends_with(".nra") || entry.library_path.find("/../") != std::string::npos ||
                 entry.library_path.find("/./") != std::string::npos ||
                 entry.library_path.find("//") != std::string::npos)) {
                report(entry.span, "invalid standard library file identity");
            }
            if (host_callback(entry)) {
                const auto file = source_file(program_, id);
                if (entry.kind != SymbolKind::Function || entry.external || entry.overrides != no_symbol ||
                    !entry.generics.empty() || !valid(entry.owner) || symbol(entry.owner).kind != SymbolKind::Module ||
                    !valid(file) || symbol(file).library_path.empty() || entry.host_binding->version == 0 ||
                    !host_service_name(entry.host_binding->name) ||
                    (entry.type.kind != TypeKind::Void && !host_data_type(entry.type))) {
                    report(entry.span, "invalid standard library host callback");
                }
                for (auto parameter : entry.parameters) {
                    if (valid(parameter) && !host_data_type(symbol(parameter).type))
                        report(entry.span, "this parameter cannot cross the host boundary");
                }
            } else if (entry.host_binding) {
                const auto file = source_file(program_, id);
                if (entry.kind != SymbolKind::Function || !entry.external || entry.has_body ||
                    entry.overrides != no_symbol || !entry.generics.empty() ||
                    !valid(entry.owner) || symbol(entry.owner).kind != SymbolKind::Module ||
                    !valid(file) || symbol(file).library_path.empty() ||
                    entry.host_binding->version == 0 || !host_service_name(entry.host_binding->name) ||
                    (entry.host_binding->started
                         ? entry.type.kind != TypeKind::Object ||
                               (entry.host_binding->success.kind != TypeKind::Void &&
                                !host_data_type(entry.host_binding->success))
                         : !host_variants(program_, entry.type))) {
                    report(entry.span, "invalid standard library host binding");
                }
                for (auto parameter : entry.parameters) {
                    if (valid(parameter) && !host_data_type(symbol(parameter).type))
                        report(entry.span, "this parameter cannot cross the host boundary");
                }
            }
        }
    }

    // The registry rules (attributes.def) and the links between attributes.
    void check_attributes(SymbolId id, const IrSymbol& entry) {
        if (const auto problem = attribute_problem(entry.kind, entry.attributes)) {
            report(entry.span, "symbol " + name(id) + ": " + *problem);
            return;
        }
        bool references = true;
        for_each_attribute_symbol(entry.attributes, [&](SymbolId target) {
            if (!valid(target)) {
                report(entry.span, "an attribute of " + name(id) + " refers to missing symbol %" + std::to_string(target));
                references = false;
            }
        });
        for (const auto& attribute : entry.attributes) {
            if (attribute.value.kind == AttributeValueKind::Type)
                check_type_references(attribute.value.type, entry.span, attribute.id == AttributeId::PublicType);
            if (attribute.id == AttributeId::PublicPayload)
                for (const auto& part : attribute.value.items) check_type_references(part.type, entry.span, true);
        }
        if (!references) return;
        if (const auto* instance = find_attribute(entry, AttributeId::ComptimeInstance)) {
            const auto& inputs = instance->value.items;
            const auto& origin = symbol(inputs[0].symbol);
            if (origin.kind != SymbolKind::Alias || !has_attribute(origin, AttributeId::ComptimeTemplate) ||
                origin.owner != entry.owner)
                report(entry.span, "invalid compile-time instance origin");
            for (const auto& input : inputs[1].items) {
                check_type_references(input.items[0].type, entry.span);
                if (input.items[1].items.size() > 1)
                    report(entry.span, "multiple values for a compile-time instance argument");
            }
        }
        if (const auto* descriptor = find_attribute(entry, AttributeId::ComptimeSnapshot)) {
            for (const auto& row : descriptor->value.items) {
                check_type_references(row.items[1].type, entry.span);
                for (const auto& part : row.items[3].items) check_type_references(part.type, entry.span);
            }
            if (!entry.constant || has_attribute(entry, AttributeId::ComptimeValue))
                report(entry.span, "invalid compile-time snapshot");
        }
        if (const auto* table = find_attribute(entry, AttributeId::ComptimeTypes)) {
            if (!has_attribute(entry, AttributeId::ComptimeOnly))
                report(entry.span, "a type result requires a compile-time function");
            for (const auto& cell : table->value.items) check_type_references(cell.type, entry.span);
        }
        if (const auto* value = find_attribute(entry, AttributeId::ComptimeValue)) {
            const auto& helper = symbol(value->value.symbol);
            if (!entry.constant || helper.kind != SymbolKind::Function || !helper.has_body ||
                helper.name != "$comptime_" + entry.name || helper.owner != entry.owner || helper.exported ||
                !helper.parameters.empty() || !helper.generics.empty() || helper.type != entry.type)
                report(entry.span, "invalid compile-time value helper");
        }
        if (has_attribute(entry, AttributeId::ComptimeTemplate) &&
            entry.kind != SymbolKind::Alias && entry.kind != SymbolKind::Function)
            report(entry.span, "a compile-time template must name a function or type");
        // A field and its hidden accessor function name each other.
        const auto accessor_of = [&](SymbolId function) -> std::optional<std::pair<SymbolId, std::uint64_t>> {
            const auto* link = find_attribute(symbol(function), AttributeId::AccessorOf);
            if (!link || link->value.items.size() != 2) return std::nullopt;
            return std::pair{link->value.items[0].symbol, link->value.items[1].integer};
        };
        for (const auto& attribute : entry.attributes) {
            switch (attribute.id) {
            case AttributeId::AccessorGet:
            case AttributeId::AccessorSet: {
                const auto function = attribute.value.symbol;
                const std::uint64_t kind = attribute.id == AttributeId::AccessorGet ? 0 : 1;
                if (symbol(function).kind != SymbolKind::Function || symbol(function).owner != entry.owner ||
                    accessor_of(function) != std::optional<std::pair<SymbolId, std::uint64_t>>{{id, kind}}) {
                    report(entry.span, "field " + name(id) + " names " + name(function) +
                                       " as an accessor that does not serve it");
                }
                break;
            }
            case AttributeId::AccessorOf: {
                const auto field = attribute.value.items[0].symbol;
                const auto link = attribute.value.items[1].integer == 0 ? AttributeId::AccessorGet
                                                                        : AttributeId::AccessorSet;
                const auto* back = symbol(field).kind == SymbolKind::Field ? find_attribute(symbol(field), link)
                                                                            : nullptr;
                // A property adapter (docs/design/Records030.md) serves a field
                // without clauses, its class's own or inherited, which does not
                // name it, so outside access to the field stays direct.
                const auto* made = find_attribute(entry, AttributeId::Generated);
                // An accessor override serves the inherited field of the
                // accessor it overrides.
                if (valid(entry.overrides)) {
                    if (accessor_of(entry.overrides) != accessor_of(id))
                        report(entry.span, "accessor override " + name(id) + " serves " + name(field) +
                                           ", which the accessor it overrides does not serve");
                    break;
                }
                if (made && made->value.items[0].text == "property.adapter") {
                    if (symbol(field).kind != SymbolKind::Field || back || !entry.has_body)
                        report(entry.span, "adapter " + name(id) + " serves " + name(field) +
                                           ", which is not a field without accessors");
                    break;
                }
                if (!back || back->value.symbol != id || symbol(field).owner != entry.owner) {
                    report(entry.span, "accessor " + name(id) + " serves " + name(field) +
                                       ", which does not name it");
                }
                break;
            }
            case AttributeId::Synchronized:
                if (!valid(entry.owner) || symbol(entry.owner).kind != SymbolKind::Class)
                    report(entry.span, "synchronized marks a method of a class, not " + name(id));
                break;
            case AttributeId::HostEffects:
                // A function with a body is summarized from its body; a
                // contract on one would be trusted by nobody.
                if (entry.has_body || !entry.external || !entry.host_binding)
                    report(entry.span, "a host-effects contract belongs to a host binding without a body, not " +
                                           name(id));
                break;
            case AttributeId::SqlWrite:
                if (!entry.has_body) report(entry.span, "a SQL write belongs to a function with a body");
                break;
            case AttributeId::SqlSchema: {
                const auto& digest = attribute.value.items[1].text;
                if (attribute.value.items[0].text.empty() || digest.size() != 64 ||
                    digest.find_first_not_of("0123456789abcdef") != std::string::npos)
                    report(entry.span, "invalid SQL schema digest");
                break;
            }
            case AttributeId::UiFactory: {
                const auto descriptor = attribute.value.symbol;
                if (valid(descriptor) && (symbol(descriptor).kind != SymbolKind::Global ||
                    !symbol(descriptor).constant || symbol(descriptor).type.kind != TypeKind::String))
                    report(entry.span, "the descriptor of " + name(id) + " must be a string constant");
                break;
            }
            case AttributeId::KernelBinding:
                if (attribute.value.items[0].text.empty())
                    report(entry.span, "a kernel binding of " + name(id) + " needs a kernel name");
                // Only a bodyless function runs its kernel; on one with a body
                // the attribute has no effect. A .nir file cannot bind a kernel
                // outside the trusted library any more than source can.
                if (!entry.has_body &&
                    (!entry.external || entry.host_binding || !entry.generics.empty() || !valid(entry.owner) ||
                     symbol(entry.owner).kind != SymbolKind::Module || !valid(source_file(program_, id)) ||
                     symbol(source_file(program_, id)).library_path.empty()))
                    report(entry.span, "invalid standard library kernel binding of " + name(id));
                break;
            case AttributeId::ParameterDefault:
            case AttributeId::ParameterDefaultVariant:
                check_parameter_default(id, entry, attribute);
                break;
            case AttributeId::FunctionExtension:
                if (entry.parameters.empty())
                    report(entry.span, "an extension function needs a receiver parameter, and " + name(id) +
                                           " has none");
                break;
            case AttributeId::ClassRecord:
                check_record(id, entry, attribute.value.symbol);
                break;
            case AttributeId::FunctionMut: {
                // A `mut` method of a record: its type is the box that
                // borrows the record, and once records are erased that box
                // is the type of its first parameter. A generic record's
                // method stays as written; its instances are erased.
                const auto& box = attribute.value.type;
                const auto held = is_primitive_reference(box) && valid(box.symbol)
                    ? record_box_value(box.symbol) : std::optional<IrType>{};
                const bool generic = valid(entry.owner) && !symbol(entry.owner).generics.empty();
                const bool method = !program_.records_erased || generic
                    ? valid(entry.owner) && has_attribute(symbol(entry.owner), AttributeId::ClassRecord) &&
                          held && held->kind == TypeKind::Record && held->symbol == entry.owner
                    : held && held->kind == TypeKind::Record && !entry.parameters.empty() &&
                          symbol(entry.parameters.front()).type == box;
                if (!method) report(entry.span, "function.mut of " + name(id) + " does not name its record's borrow");
                break;
            }
            case AttributeId::StaticImplements: {
                // docs/design/Records030.md: the requirement is a bodyless
                // static function of an interface, and its implementation a
                // static function with a body and as many parameters.
                const auto requirement = attribute.value.items[0].symbol;
                const auto& required = symbol(requirement);
                const bool is_requirement = required.kind == SymbolKind::Function && !required.has_body &&
                    !required.external && valid(required.owner) && is_static_scope(symbol(required.owner)) &&
                    valid(symbol(required.owner).owner) &&
                    symbol(symbol(required.owner).owner).kind == SymbolKind::Interface;
                if (!is_requirement || !entry.has_body || !valid(entry.owner) ||
                    symbol(entry.owner).kind != SymbolKind::Module ||
                    entry.parameters.size() != required.parameters.size())
                    report(entry.span, "static.implements of " + name(id) + " names " + name(requirement) +
                                           ", which it does not implement");
                break;
            }
            case AttributeId::AccessorVirtual:
                if (!find_attribute(entry, AttributeId::AccessorOf) || !entry.has_body)
                    report(entry.span, "accessor.virtual marks an accessor with a body, not " + name(id));
                break;
            case AttributeId::PropertyRequirement: {
                const auto setter = attribute.value.items[1].integer == 1;
                const auto expected = std::string(setter ? "$set_" : "$get_") + attribute.value.items[0].text;
                if (entry.has_body || entry.name != expected || !valid(entry.owner) ||
                    symbol(entry.owner).kind != SymbolKind::Interface ||
                    entry.parameters.size() != (setter ? 1U : 0U))
                    report(entry.span, "property requirement " + name(id) + " is not a bodyless '" + expected +
                                           "' of an interface");
                break;
            }
            case AttributeId::Generated: {
                const auto& generator = attribute.value.items[0].text;
                const bool endpoint = entry.kind == SymbolKind::Module && entry.name == "$endpoint_adapter" &&
                    (generator == "endpoint.web" || generator == "endpoint.server" || generator == "endpoint.desktop");
                if (generator != "record" && generator != "property.adapter" && generator != "derive:json.codec" &&
                    !endpoint &&
                    !(generator == "route" && entry.kind == SymbolKind::Function && entry.name.starts_with("$routes_")))
                    report(entry.span, name(id) + " names the unknown generator '" + generator + "'");
                break;
            }
            default:
                break;
            }
        }
    }

    // A record (value_record.hpp) names its own constructor, and has the
    // record type kind. Its components are `last`, or `let` where they are
    // assigned through a writable place.
    void check_record(SymbolId id, const IrSymbol& entry, SymbolId constructor) {
        if (symbol(constructor).kind != SymbolKind::Function || symbol(constructor).owner != id ||
            symbol(constructor).name != "init")
            report(entry.span, "record " + name(id) + " names " + name(constructor) + " as its constructor");
        if (entry.type.kind != TypeKind::Record || entry.type.symbol != id)
            report(entry.span, "record " + name(id) + " does not have the record type kind");
        if (!program_.records_erased) check_record_conversions(id, entry);
    }

    // A record that conforms to Convertible<T> has a `convert` alternative
    // of its own that returns T, or an interface's default `convert` that
    // does (docs/lang/Types.md, Conversions): specialization calls the
    // record's alternative directly, selected by the call's result type.
    void check_record_conversions(SymbolId id, const IrSymbol& entry) {
        const auto views = nominal_views(program_, entry.type);
        const auto converts = [&](const IrSymbol& function, const IrType& target) {
            return function.kind == SymbolKind::Function && function.parameters.empty() && function.type == target;
        };
        for (const auto& view : views) {
            if (!convertible_interface(program_, view.symbol) || view.arguments.size() != 1) continue;
            const auto& target = view.arguments.front();
            bool found = false;
            for (SymbolId member = 0; member < program_.symbols.size() && !found; ++member) {
                const auto& item = program_.symbols[member];
                if (item.owner != id || item.kind != SymbolKind::Function) continue;
                const bool named = item.name == "convert" ||
                    (valid(item.overload_group) && symbol(item.overload_group).owner == id &&
                     symbol(item.overload_group).name == "convert");
                found = named && converts(item, target);
            }
            for (const auto& other : views) {
                if (found) break;
                if (!valid(other.symbol) || symbol(other.symbol).kind != SymbolKind::Interface ||
                    convertible_interface(program_, other.symbol))
                    continue;
                for (SymbolId member = 0; member < program_.symbols.size() && !found; ++member) {
                    const auto& item = program_.symbols[member];
                    found = item.owner == other.symbol && item.name == "convert" && item.has_body &&
                            (converts(item, target) || (item.kind == SymbolKind::Function && item.parameters.empty() &&
                                                        open_type(item.type)));
                }
            }
            if (!found)
                report(entry.span, "record " + name(id) + " conforms to Convertible<" + describe(target) +
                                       "> but has no 'convert' alternative that returns it");
        }
    }

    // A default (docs/design/Calls030.md) belongs to a parameter of a
    // function without a variadic parameter, and its literal is a value of
    // the parameter's type.
    void check_parameter_default(SymbolId id, const IrSymbol& entry, const IrAttribute& attribute) {
        if (!valid(entry.owner) || symbol(entry.owner).kind != SymbolKind::Function ||
            symbol(entry.owner).variadic != VariadicKind::None) {
            report(entry.span, "a default of " + name(id) + " belongs to a parameter of a function without a variadic "
                                                             "parameter");
            return;
        }
        // A default of an optional parameter other than its `nil` is a
        // constant of the payload type, which a call lifts.
        const auto payload = optional_payload(entry.type);
        if (attribute.id == AttributeId::ParameterDefaultVariant) {
            const auto& type = entry.type;
            const auto& variant = symbol(attribute.value.symbol);
            // After specialization a one-word `C?` parameter has the type C,
            // and its `nil` default names None of the erased instance.
            const auto erased = variant.kind == SymbolKind::Variant && type.kind != TypeKind::Enum &&
                                library_optional_payload(program_, variant.owner) == std::optional<IrType>(type);
            const auto lifted = payload && payload->kind == TypeKind::Enum && payload->symbol == variant.owner;
            if (variant.kind != SymbolKind::Variant || !variant.payload_types.empty() ||
                (!erased && !lifted && (type.kind != TypeKind::Enum || type.symbol != variant.owner)))
                report(entry.span, "the default of " + name(id) + " is not a variant without payload of its type");
            return;
        }
        const auto kind = attribute.value.items[0].integer;
        const auto& type = payload && kind != 5 ? *payload : entry.type;
        const auto& literal = attribute.value.items[1];
        const auto width = [&]() -> unsigned {
            unsigned bits = 0;
            const auto digits = std::string_view(type.name).substr(type.name.starts_with("int") ? 3 : 4);
            std::from_chars(digits.data(), digits.data() + digits.size(), bits);
            return bits;
        };
        bool fits = false;
        switch (kind) {
        case 0:
            fits = type.kind == TypeKind::Bool && literal.kind == AttributeValueKind::Bool;
            break;
        case 1:
            if (type.kind == TypeKind::Integer && type.name.starts_with("int") &&
                literal.kind == AttributeValueKind::Signed) {
                const auto bits = width();
                const auto value = attribute_signed_value(literal);
                fits = bits == 64 || (value >= -(std::int64_t{1} << (bits - 1)) &&
                                      value < (std::int64_t{1} << (bits - 1)));
            }
            break;
        case 2:
            if (type.kind == TypeKind::Integer && type.name.starts_with("uint") &&
                literal.kind == AttributeValueKind::Unsigned) {
                const auto bits = width();
                fits = bits == 64 || literal.integer < (std::uint64_t{1} << bits);
            }
            // A character's default is its code point, a scalar value.
            if (type.kind == TypeKind::Char && literal.kind == AttributeValueKind::Unsigned)
                fits = literal.integer <= 0x10FFFF && (literal.integer < 0xD800 || literal.integer > 0xDFFF);
            break;
        case 3:
            if (const auto format = float_format(type); format && literal.kind == AttributeValueKind::Unsigned)
                fits = format->width() == 64 || literal.integer < (std::uint64_t{1} << format->width());
            break;
        case 4:
            fits = type.kind == TypeKind::String && literal.kind == AttributeValueKind::Text;
            break;
        default:
            fits = class_reference(type) && literal.kind == AttributeValueKind::Bool && literal.integer == 0;
            break;
        }
        if (!fits) report(entry.span, "the default of " + name(id) + " is not a value of " + type.name);
    }

    void check_static_constants() {
        std::set<SymbolId> fields;
        for (const auto& constant : program_.static_constants) {
            const auto& value = constant.value;
            if (!valid(constant.field) || !fields.insert(constant.field).second ||
                symbol(constant.field).kind != SymbolKind::Global || !symbol(constant.field).constant ||
                !valid(symbol(constant.field).owner) || !is_static_scope(symbol(symbol(constant.field).owner)) ||
                !prepared_constant(value)) {
                report(value.span, "invalid prepared static constant");
                continue;
            }
            const auto& field = symbol(constant.field);
            Context context{field.owner};
            check_value(value, context);
            require_assignable(value.type, field.type, value.span, "static constant");
        }
    }

    void check_bodies() {
        std::set<SymbolId> owners;
        for (const auto& body : program_.bodies) {
            Span span;
            if (!valid(body.owner)) {
                report(span, "body owner %" + std::to_string(body.owner) + " does not exist");
                continue;
            }
            const auto& owner = symbol(body.owner);
            span = owner.span;
            if (!owners.insert(body.owner).second) {
                report(span, "symbol " + name(body.owner) + " has more than one body");
            }
            Context context{body.owner, no_symbol, 0};
            switch (owner.kind) {
            case SymbolKind::Function:
                if (!owner.has_body || owner.external) {
                    report(span, "function " + name(body.owner) + " has a body but is not defined here");
                }
                context.function = body.owner;
                break;
            case SymbolKind::File:
            case SymbolKind::Module:
            case SymbolKind::Class:
            case SymbolKind::Interface:
                break;
            default:
                report(span, "symbol " + name(body.owner) + " cannot own a body");
                continue;
            }
            yields_.clear();
            base_start_ = constructor_start(body);
            endpoint_budget_ = endpoint_budget_wrapper(program_, body) ? &body.instructions.front() : nullptr;
            check_region(body.instructions, context);
            if (!program_.records_erased) check_last_stores(body, context.function);
            check_yield_indexes(span);
            if (context.function != no_symbol && owner.type.kind != TypeKind::Void &&
                !always_returns(body.instructions)) {
                report(span, "function " + name(body.owner) + " can finish without returning " +
                             describe(owner.type));
            }
        }
        base_start_ = nullptr;
        check_constructor_starts();
    }

    // A class whose base is not the root has a base the converter
    // initializes first: in a declared constructor it runs the statement
    // after the parameters' reference preparations as the base's
    // constructor, then the class's field initializers, then the rest
    // (converter.cpp, compile_constructor). That statement is what source
    // requires there (E0506): `super.init(...)`, a BaseInitialize.
    static bool derived(const IrProgram& program, SymbolId cls) {
        const auto& item = program.symbols[cls];
        return item.kind == SymbolKind::Class && item.base < program.symbols.size() &&
               program.symbols[item.base].name != "$class";
    }

    // The index of a constructor's first statement, after its parameters'
    // reference preparations.
    static std::size_t first_statement(const IrBody& body) {
        std::size_t start = 0;
        while (start < body.instructions.size() &&
               reference_preparation(body.instructions[start]) == ReferencePreparation::Parameter)
            ++start;
        return start;
    }

    // The BaseInitialize a constructor starts with, after its parameters'
    // reference preparations, or nullptr.
    const IrNode* constructor_start(const IrBody& body) const {
        if (!valid(body.owner)) return nullptr;
        const auto& function = symbol(body.owner);
        if (function.kind != SymbolKind::Function || function.name != "init" || !valid(function.owner) ||
            symbol(function.owner).kind != SymbolKind::Class)
            return nullptr;
        const auto start = first_statement(body);
        if (start == body.instructions.size()) return nullptr;
        const auto* statement = &body.instructions[start];
        if (statement->op == IrOp::Discard && statement->operands.size() == 1) statement = &statement->operands.front();
        // Arguments given by name are evaluated in written order into
        // locals first: the call is the result of a scoped value whose
        // other statements initialize those locals (finish_call).
        if (statement->op == IrOp::ScopedValue && !statement->body.empty()) {
            if (!std::all_of(statement->body.begin(), statement->body.end() - 1,
                             [](const IrNode& item) { return item.op == IrOp::Initialize; }))
                return nullptr;
            statement = &statement->body.back();
        }
        return statement->op == IrOp::BaseInitialize ? statement : nullptr;
    }

    // The first return, yield, or break or continue outside every loop of
    // `node`, at any depth, or nullptr.
    static const IrNode* leaving(const IrNode& node, unsigned loops) {
        if (node.op == IrOp::Return || node.op == IrOp::Yield) return &node;
        if ((node.op == IrOp::Break || node.op == IrOp::Continue) && loops == 0) return &node;
        for (const auto& item : node.operands)
            if (const auto* found = leaving(item, loops)) return found;
        for (const auto& item : node.body)
            if (const auto* found = leaving(item, node.op == IrOp::Loop ? loops + 1 : loops)) return found;
        for (const auto& item : node.alternative)
            if (const auto* found = leaving(item, loops)) return found;
        return nullptr;
    }

    // Every constructor of a derived class starts with its base's
    // constructor; one that names none runs the base's implicit
    // constructor, valid as an allocation without a constructor is.
    void check_constructor_starts() {
        std::map<SymbolId, const IrBody*> bodies;
        for (const auto& body : program_.bodies) bodies.emplace(body.owner, &body);
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& function = program_.symbols[id];
            if (function.kind != SymbolKind::Function || function.name != "init" || !function.has_body ||
                function.external || !valid(function.owner) || !derived(program_, function.owner))
                continue;
            if (aside_.contains(id)) continue;
            const auto found = bodies.find(id);
            // Specialization leaves a generic class's constructors without a
            // body; their copies in its instances are checked.
            if (found == bodies.end() && !symbol(function.owner).generics.empty()) continue;
            const auto* start = found == bodies.end() ? nullptr : constructor_start(*found->second);
            if (!start) {
                report(function.span, "the constructor " + name(id) + " does not first run a constructor of " +
                                                    name(symbol(function.owner).base));
                continue;
            }
            // Control reaches the base's constructor before it can leave
            // the constructor: nothing in the reference preparations or
            // the first statement returns, yields, or leaves a loop it is
            // not inside. A function value made there has its own body.
            const auto& instructions = found->second->instructions;
            for (std::size_t i = 0; i <= first_statement(*found->second); ++i)
                if (const auto* exit = leaving(instructions[i], 0)) {
                    const std::string what = exit->op == IrOp::Return  ? "a return"
                                             : exit->op == IrOp::Yield ? "a yield"
                                                                       : "loop control";
                    report(exit->span, "the constructor " + name(id) + " can leave before it runs a constructor of " +
                                           name(symbol(function.owner).base) + ": " + what +
                                           (i < first_statement(*found->second) ? " in a reference preparation before it"
                                                                                : " in the statement that runs it"));
                    break;
                }
            if (start->symbol == no_symbol)
                if (const auto needs = chains_.blocking(symbol(function.owner).base); needs != no_symbol)
                    report(start->span, "the constructor " + name(id) + " runs no constructor of " +
                                                      name(needs) + ", whose constructors all take arguments");
        }
    }

    void check_region(const std::vector<IrNode>& region, Context& context) {
        scopes_.emplace_back();
        const auto cleanups = context.cleanups;
        const auto facts = enum_tags_.size();
        for (const auto& node : region) {
            check_statement(node, context);
            after_statement(node);
            // A Cleanup is registered from where it stands to the end of
            // its block.
            if (node.op == IrOp::Cleanup) ++context.cleanups;
        }
        context.cleanups = cleanups;
        enum_tags_.resize(facts);
        scopes_.pop_back();
    }

    // docs/design/Lifetime030.md, Lowering and artifacts: a Cleanup is a
    // direct statement of a block of a function body; its lists neither
    // break nor continue, and its return list exists only in a function
    // that returns a value.
    void check_cleanup(const IrNode& node, Context& context) {
        expect_operands(node, 0, "cleanup");
        if (context.function == no_symbol) report(node.span, "a cleanup appears outside a function body");
        if (context.scoped_value) report(node.span, "a cleanup appears among the statements of a scoped value");
        if (context.cleanup_list) report(node.span, "a cleanup appears inside a cleanup list");
        if (node.body.empty()) report(node.span, "a cleanup has an empty list");
        const auto loop_control = [](const auto& self, const std::vector<IrNode>& region) -> bool {
            return std::ranges::any_of(region, [&](const IrNode& item) {
                return item.op == IrOp::Break || item.op == IrOp::Continue ||
                       (item.op != IrOp::Loop && (self(self, item.body) || self(self, item.alternative)));
            });
        };
        if (loop_control(loop_control, node.body) || loop_control(loop_control, node.alternative))
            report(node.span, "a cleanup list contains break or continue");
        if (!node.alternative.empty() && valid(context.function) && symbol(context.function).type.kind == TypeKind::Void)
            report(node.span, "a cleanup has a return list in a function that returns no value");
        auto inner = context;
        inner.cleanup_list = true;
        inner.loops = 0;
        check_region(node.body, inner);
        inner.return_list = true;
        check_region(node.alternative, inner);
    }

    // A Yield is a direct statement of a function that carries
    // generator.resume, outside every task scope and every registered
    // cleanup, and no local is in scope where it stands.
    void check_yield(const IrNode& node, const Context& context) {
        expect_operands(node, 0, "yield");
        if (!valid(context.function) || !has_attribute(symbol(context.function), AttributeId::GeneratorResume))
            report(node.span, "a yield appears outside a generator's resume function");
        if (context.task_scopes != 0) report(node.span, "a yield appears inside a task scope");
        if (context.cleanups != 0 || context.cleanup_list) report(node.span, "a yield appears with a cleanup pending");
        for (const auto& scope : scopes_)
            for (const auto local : scope)
                if (valid(local) && symbol(local).kind == SymbolKind::Local)
                    report(node.span, "a yield appears in the scope of the local " + name(local));
        std::uint64_t index = 0;
        const auto [end, error] = std::from_chars(node.text.data(), node.text.data() + node.text.size(), index);
        if (error != std::errc{} || end != node.text.data() + node.text.size() || index == 0)
            report(node.span, "a yield's suspension index is not a positive integer");
        yields_.push_back(index);
    }

    void check_yield_indexes(const Span& span) {
        for (std::size_t i = 0; i < yields_.size(); ++i)
            if (yields_[i] != i + 1) {
                report(span, "the suspension indexes of a body are not 1 to " + std::to_string(yields_.size()) +
                             " in written order");
                return;
            }
    }

    bool visible(SymbolId local) const {
        return std::ranges::any_of(scopes_, [local](const auto& scope) {
            return std::ranges::find(scope, local) != scope.end();
        });
    }

    void check_node(const IrNode& node) {
        if (node.span.file.empty()) {
            report(node.span, "operation has no source span");
        }
        check_type_references(node.type, node.span);
        for (const auto& argument : node.type_arguments) {
            check_type_references(argument, node.span, false, node.op == IrOp::MakeClosure);
        }
        if (node.poll && node.op != IrOp::Loop && node.op != IrOp::Call && node.op != IrOp::VirtualCall &&
            node.op != IrOp::CallClosure) {
            report(node.span, "a poll marks an operation that is neither a loop nor a call");
        }
    }

    bool expect_operands(const IrNode& node, std::size_t count, std::string_view operation) {
        if (node.operands.size() != count) {
            report(node.span, std::string(operation) + " expects " + std::to_string(count) +
                              " operand(s), found " + std::to_string(node.operands.size()));
            return false;
        }
        return true;
    }

    void expect_no_regions(const IrNode& node, std::string_view operation) {
        if (!node.body.empty() || !node.alternative.empty()) {
            report(node.span, std::string(operation) + " cannot have nested regions");
        }
    }

    void expect_type(const IrNode& node, TypeKind kind, std::string_view role) {
        if (node.type.kind != kind) {
            report(node.span, std::string(role) + " has type " + describe(node.type) + ", expected " +
                              std::string(kind_name(kind)));
        }
    }

    void check_statement(const IrNode& node, Context& context) {
        check_node(node);
        if (!is_statement(node.op)) {
            report(node.span, "an expression operation appears in a statement region");
            check_expression(node, context, true);
            return;
        }
        if (node.op != IrOp::Block && node.op != IrOp::Branch && node.op != IrOp::Loop &&
            node.op != IrOp::TaskScope && node.op != IrOp::Cleanup) {
            expect_no_regions(node, "a simple statement");
        }
        if (node.type.kind != TypeKind::Void) {
            report(node.span, "a statement has type " + describe(node.type));
        }
        switch (node.op) {
        case IrOp::Initialize: check_initialize(node, context); break;
        case IrOp::Store: check_store(node, context); break;
        case IrOp::Discard:
            if (expect_operands(node, 1, "discard")) {
                check_expression(node.operands.front(), context, true);
            }
            break;
        case IrOp::Block:
            expect_operands(node, 0, "block");
            if (!node.alternative.empty()) {
                report(node.span, "a block has an else region");
            }
            check_region(node.body, context);
            break;
        case IrOp::Branch: {
            if (expect_operands(node, 1, "branch")) {
                check_value(node.operands.front(), context);
                expect_type(node.operands.front(), TypeKind::Bool, "branch condition");
            }
            const auto selected = node.operands.empty() ? std::nullopt : tag_fact(node.operands.front());
            if (selected) any_tags_.push_back(*selected);
            const auto facts = enum_tags_.size();
            if (!node.operands.empty())
                if (const auto fact = enum_fact(node.operands.front(), true)) enum_tags_.push_back(*fact);
            check_region(node.body, context);
            enum_tags_.resize(facts);
            if (selected) any_tags_.pop_back();
            if (!node.operands.empty())
                if (const auto fact = enum_fact(node.operands.front(), false)) enum_tags_.push_back(*fact);
            check_region(node.alternative, context);
            enum_tags_.resize(facts);
            break;
        }
        case IrOp::Loop:
            if (expect_operands(node, 1, "loop")) {
                check_value(node.operands.front(), context);
                expect_type(node.operands.front(), TypeKind::Bool, "loop condition");
            }
            ++context.loops;
            check_region(node.body, context);
            --context.loops;
            if (transfers_control(node.alternative)) {
                report(node.span, "a loop latch contains return, break, or continue");
            }
            check_region(node.alternative, context);
            break;
        case IrOp::TaskScope:
            if (!node.operands.empty() && expect_operands(node, 1, "budgeted task scope")) {
                const auto& budget = node.operands.front();
                check_expression(budget, context, false);
                if (budget.op != IrOp::Integer || budget.type != IrType{TypeKind::Integer, "uint64", no_symbol, {}})
                    report(budget.span, "a task scope budget must be a uint64 constant");
                else if (&node != endpoint_budget_)
                    report(node.span, "a budgeted task scope must be the whole body of an .Endpoint function, "
                                      "with its .MaxSteps steps");
            }
            if (!node.alternative.empty()) {
                report(node.span, "a task scope has an else region");
            }
            if (context.function == no_symbol) {
                report(node.span, "a task scope appears outside a function body");
            }
            // With a symbol, the constant uint64 local that receives the
            // scope's identity for its handle.
            if (node.symbol != no_symbol &&
                (!valid(node.symbol) || symbol(node.symbol).kind != SymbolKind::Local ||
                 symbol(node.symbol).type != IrType{TypeKind::Integer, "uint64", no_symbol, {}})) {
                report(node.span, "a task scope's identity is a uint64 local");
            } else if (node.symbol != no_symbol) {
                if (initialized_[node.symbol]) report(node.span, "a task scope's identity is initialized twice");
                initialized_[node.symbol] = true;
            }
            ++context.task_scopes;
            // The identity is set on entry and visible in the body only.
            scopes_.emplace_back();
            if (valid(node.symbol)) scopes_.back().push_back(node.symbol);
            check_region(node.body, context);
            scopes_.pop_back();
            --context.task_scopes;
            break;
        case IrOp::Return: check_return(node, context); break;
        case IrOp::Cleanup: check_cleanup(node, context); break;
        case IrOp::Yield: check_yield(node, context); break;
        case IrOp::Break:
        case IrOp::Continue:
            expect_operands(node, 0, "loop control");
            if (context.loops == 0) {
                report(node.span, "loop control appears outside a loop");
            }
            break;
        case IrOp::Fail:
            expect_operands(node, 0, "fail");
            if (node.text == "absent-optional" || node.text == "absent-reference") {
                // The unwrap of an optional (`e as T`): its one type
                // argument is the optional, or after specialization the
                // one-word reference that represents it.
                if (node.type_arguments.size() != 1) report(node.span, "fail of an unwrap names no optional type");
            } else if (node.text != "iteration" &&
                ((node.text != "view-bounds" && node.text != "stale-list-view") ||
                 !trusted_pointer_declaration(program_, context.owner))) {
                report(node.span, "fail names unknown failure '" + node.text + "'");
            }
            break;
        case IrOp::TrapMessage:
            if (expect_operands(node, 1, "trap with a message")) {
                check_value(node.operands.front(), context);
                expect_type(node.operands.front(), TypeKind::String, "trap message");
            }
            break;
        case IrOp::Destroy:
            if (expect_operands(node, 1, "destroy")) {
                const auto& object = node.operands.front();
                check_value(object, context);
                if (object.type.kind != TypeKind::Object || object.type.symbol != node.symbol) {
                    report(node.span, "destroy names a class other than its operand's type " +
                                      describe(object.type));
                }
            }
            break;
        default:
            break;
        }
    }

    // A spawn starts a function value of no arguments. Specialization turns
    // that value into the allocation of its capture layout, whose static
    // type is the signature layout it derives from.
    void check_spawn(const IrNode& node, const Context& context) {
        if (node.type != IrType{TypeKind::Integer, "uint64", no_symbol, {}}) {
            report(node.span, "spawn result must be uint64");
        }
        if (context.task_scopes == 0) {
            report(node.span, "spawn appears outside a task scope of its function body");
        }
        if (!expect_operands(node, 1, "spawn")) return;
        const auto& body = node.operands.front();
        if (body.op != IrOp::MakeClosure && body.op != IrOp::Allocate) {
            report(node.span, "spawn requires the function value it starts as its operand");
            return;
        }
        if (body.op == IrOp::MakeClosure &&
            (!is_function_value(body.type) || body.type.arguments.size() != 1)) {
            report(node.span, "spawn requires a function value that takes no arguments");
        }
        if (body.op == IrOp::MakeClosure && body.type.arguments.size() == 1 &&
            body.type.arguments.front().kind == TypeKind::Void) {
            report(node.span, "a spawned function value returns a value");
        }
    }

    void check_scheduler_call(const IrNode& node) {
        if (node.symbol != no_symbol) {
            report(node.span, "a scheduler call names its operation in text only");
        }
        const IrType uint64{TypeKind::Integer, "uint64", no_symbol, {}};
        const IrType uint32{TypeKind::Integer, "uint32", no_symbol, {}};
        const auto value = [](const IrType& type) {
            return type.kind != TypeKind::Void && type.kind != TypeKind::Module;
        };
        if (node.text == select_operation || node.text == select_with_default) {
            // Arms in source order: a uint32 kind literal and its operands.
            if (!node.type_arguments.empty()) report(node.span, "a select takes no type arguments");
            if (node.type != uint64) report(node.span, "a select result must be uint64");
            std::size_t index = 0;
            std::size_t arms = 0;
            while (index < node.operands.size()) {
                const auto& kind = node.operands[index];
                if (kind.op != IrOp::Integer || kind.type != uint32 ||
                    (kind.text != "0" && kind.text != "1" && kind.text != "2" && kind.text != "3" && kind.text != "4")) {
                    report(kind.span, "a select arm begins with its kind, a uint32 literal from 0 to 4");
                    return;
                }
                const std::size_t operands = kind.text == "1" ? 2 : 1;
                if (index + operands >= node.operands.size()) {
                    report(kind.span, "a select arm lacks its operands");
                    return;
                }
                const auto& target = node.operands[index + 1];
                // A join waits on a uint64 task, a request arm (NeuraIR 1.20) on
                // a started request's uint64 handle, every other arm on an object.
                if (kind.text == "2" || kind.text == "4" ? target.type != uint64 : target.type.kind != TypeKind::Object) {
                    report(target.span, "a select arm waits on an object, or on a uint64 task or request handle");
                }
                if (operands == 2 && !value(node.operands[index + 2].type)) {
                    report(node.operands[index + 2].span, "a select send arm needs a value");
                }
                index += 1 + operands;
                ++arms;
            }
            if (arms == 0) report(node.span, "a select needs at least one arm");
            return;
        }
        const auto operation = scheduler_operation(node.text);
        if (!operation) {
            report(node.span, "scheduler call names unknown operation '" + node.text + "'");
            return;
        }
        if (node.type_arguments.size() != (operation->typed ? 1U : 0U)) {
            report(node.span, "scheduler operation '" + node.text + "' has the wrong number of type arguments");
        }
        const auto matches = [&](char letter, const IrType& type) {
            switch (letter) {
            // A function value of no arguments, or after specialization the
            // object of its signature layout.
            case 'f': return type.kind == TypeKind::Object || (is_function_value(type) && type.arguments.size() == 1);
            case 'l': return type.kind == TypeKind::List && type.arguments.size() == 1 && type.arguments.front() == uint64;
            case 'a': return type.kind == TypeKind::Array && type.arguments.size() == 1;
            case 'u': return type == uint64;
            case 'i': return type == IrType{TypeKind::Integer, "int64", no_symbol, {}};
            case 'c': return type == uint32;
            case 'b': return type.kind == TypeKind::Bool;
            case 'o': return type.kind == TypeKind::Object;
            case 'v': return value(type);
            case '0': return type.kind == TypeKind::Void;
            default: return false;
            }
        };
        if (!expect_operands(node, operation->arguments.size(), "scheduler call")) return;
        for (std::size_t i = 0; i < node.operands.size(); ++i) {
            if (!matches(operation->arguments[i], node.operands[i].type)) {
                report(node.operands[i].span, "scheduler operation '" + node.text + "' argument " +
                                               std::to_string(i + 1) + " has type " + describe(node.operands[i].type));
            }
        }
        // A take of a request whose service answers no value is void.
        const bool void_take = node.text == "request.take" && node.type.kind == TypeKind::Void &&
                               node.type_arguments.size() == 1 && node.type_arguments.front().kind == TypeKind::Void;
        if (!void_take && !matches(operation->result, node.type)) {
            report(node.span, "scheduler operation '" + node.text + "' has result type " + describe(node.type));
        }
        // The function an isolated item runs is fixed where it is written.
        if (operation->arguments.starts_with('f') && node.operands.front().op != IrOp::MakeClosure &&
            node.operands.front().op != IrOp::Allocate) {
            report(node.operands.front().span, "scheduler operation '" + node.text +
                                               "' takes a function value written at the call");
        }
    }

    void check_initialize(const IrNode& node, Context& context) {
        // NeuraIR 1.10: without an operand, a deferred declaration.
        const bool deferred = is_deferred_initialize(node);
        if (!deferred && !expect_operands(node, 1, "initialize")) {
            return;
        }
        if (!deferred) check_value(node.operands.front(), context);
        if (!valid(node.symbol)) {
            report(node.span, "initialize refers to missing symbol " + name(node.symbol));
            return;
        }
        const auto& target = symbol(node.symbol);
        if (has_attribute(target, AttributeId::ModuleRequirement))
            report(node.span, "a module requirement cannot have an initializer");
        // A record borrow temporary holds its function's own `&R` parameter.
        if (!program_.records_erased && target.kind == SymbolKind::Local &&
            record_borrow(target.type) && borrow_temporary(node.symbol)) {
            const auto* from = deferred ? nullptr : &node.operands.front();
            if (!from || from->op != IrOp::Load || !from->operands.empty() || !valid(from->symbol) ||
                symbol(from->symbol).kind != SymbolKind::Parameter || symbol(from->symbol).owner != context.function ||
                symbol(from->symbol).type != target.type)
                report(node.span, "local " + name(node.symbol) + " has the type " + describe(target.type) +
                                      ", a record borrow, which only a parameter may have, and is not initialized "
                                      "from its function's parameter");
        }
        if (target.kind != SymbolKind::Local && target.kind != SymbolKind::Global &&
            target.kind != SymbolKind::Field) {
            report(node.span, "initialize targets " + name(node.symbol) + ", which is not a binding");
            return;
        }
        if (deferred && target.kind != SymbolKind::Local) {
            report(node.span, "a deferred initialization declares only a local, not " + name(node.symbol));
        } else if (deferred && !deferred_binding(target)) {
            report(node.span, "a deferred initialization of " + name(node.symbol) +
                              " needs binding.last with deferred set");
        } else if (!deferred && deferred_binding(target)) {
            report(node.span, "binding " + name(node.symbol) + " is deferred but initialized with a value");
        }
        if (context.scoped_value && target.kind != SymbolKind::Local)
            report(node.span, "a scoped value can initialize only local bindings");
        if (target.owner != context.owner) {
            report(node.span, "initialize of " + name(node.symbol) + " appears outside its owner's body");
        }
        if (initialized_[node.symbol]) {
            report(node.span, "binding " + name(node.symbol) + " is initialized more than once");
        }
        initialized_[node.symbol] = true;
        if (!deferred) require_assignable(node.operands.front().type, target.type, node.span, "initializer");
        if (target.kind == SymbolKind::Local) {
            scopes_.back().push_back(node.symbol);
        }
    }

    // The type of the `$value` of the borrow box `layout`, when it has one.
    std::optional<IrType> record_box_value(SymbolId layout) const {
        for (SymbolId id = 0; id < program_.symbols.size(); ++id)
            if (program_.symbols[id].owner == layout && program_.symbols[id].kind == SymbolKind::Field &&
                program_.symbols[id].name == "$value")
                return program_.symbols[id].type;
        return std::nullopt;
    }

    // Whether `type` is the borrow box `&R` of a record.
    bool record_borrow(const IrType& type) const {
        if (!is_primitive_reference(type) || !valid(type.symbol)) return false;
        const auto known = record_borrows_.find(type.symbol);
        if (known != record_borrows_.end()) return known->second;
        const auto held = record_box_value(type.symbol);
        return record_borrows_[type.symbol] = held && held->kind == TypeKind::Record;
    }

    // Whether a record borrow is a part of `type` other than `type` itself
    // and a function value's parameter: an element, a component, a payload,
    // a type argument or a function value's result.
    bool nested_record_borrow(const IrType& type) const {
        const bool function = is_function_value(type);
        for (std::size_t i = 0; i < type.arguments.size(); ++i) {
            const auto& argument = type.arguments[i];
            if (!(function && i + 1 < type.arguments.size()) && record_borrow(argument)) return true;
            if (nested_record_borrow(argument)) return true;
        }
        return false;
    }

    // The one local that lowering makes to hold an `&R`: `$update_place`,
    // the saved holder of a place a component store rebuilds
    // (capture_record_root), a constant initialized from an `&R` parameter
    // of its function (check_initialize).
    bool borrow_temporary(SymbolId id) const {
        const auto& local = symbol(id);
        return local.kind == SymbolKind::Local && local.name == "$update_place" && local.constant &&
               !deferred_binding(local);
    }

    // Whether `id` is a constructor of a class, a record's among them.
    bool class_constructor(SymbolId id) const {
        return valid(id) && symbol(id).kind == SymbolKind::Function && symbol(id).name == "init" &&
               valid(symbol(id).owner) && symbol(symbol(id).owner).kind == SymbolKind::Class;
    }

    // A class's constructor overrides nothing and nothing overrides it, no
    // attribute names it but its own record's class.record, and no
    // interface requires a function named `init`, which a constructor would
    // implement by its name.
    void check_constructor_links(SymbolId id, const IrSymbol& entry) {
        const auto refuse = [&](const std::string& what) {
            report(entry.span, what + ": a constructor runs only on a new object");
        };
        if (valid(entry.overrides) && class_constructor(id))
            refuse("the constructor " + name(id) + " overrides " + name(entry.overrides));
        if (valid(entry.overrides) && class_constructor(entry.overrides))
            refuse(name(id) + " overrides the constructor " + name(entry.overrides));
        const auto* record = find_attribute(entry, AttributeId::ClassRecord);
        for_each_attribute_symbol(entry.attributes, [&](SymbolId target) {
            if (class_constructor(target) && !(record && record->value.symbol == target && symbol(target).owner == id))
                refuse("an attribute of " + name(id) + " names the constructor " + name(target));
        });
        if (entry.kind == SymbolKind::Function && entry.name == "init" && valid(entry.owner) &&
            symbol(entry.owner).kind == SymbolKind::Interface)
            refuse("the interface " + name(entry.owner) + " requires " + name(id) +
                   ", which a class's constructor would implement");
    }

    // A borrow of an element of an array or a list, or of a record's
    // component: a view of its container or of the record that holds it
    // (Types.md, Records), named by its place rather than by a symbol.
    static const IrNode& unscoped(const IrNode& node) {
        const auto* place = &node;
        while (place->op == IrOp::ScopedValue && !place->body.empty()) place = &place->body.back();
        return *place;
    }

    bool record_view(const IrNode& node) const {
        const auto& place = unscoped(node.operands.front());
        return place.op == IrOp::Index || place.op == IrOp::Project ||
               (place.op == IrOp::Field && place.operands.size() == 1 &&
                (place.operands.front().type.kind == TypeKind::Record || place.operands.front().type.kind == TypeKind::Tuple));
    }

    void check_record_view(const IrNode& node, SymbolId function) {
        const auto& place = unscoped(node.operands.front());
        const auto refuse = [&](const std::string& reason) {
            report(node.span, "an element or component borrow " + reason);
        };
        const auto boxed = is_primitive_reference(node.type) && valid(node.type.symbol)
            ? record_box_value(node.type.symbol) : std::optional<IrType>{};
        // A record's component may also be a scalar, or a type parameter's
        // value, that a primitive reference holds (Types.md, Exclusivity):
        // `&p.x` of an `&int` is a Field of the component on the record, as
        // lowering writes it; once records are erased, a Project of a tuple.
        const bool component = program_.records_erased
            ? place.op == IrOp::Project && place.operands.size() == 1 &&
                  place.operands.front().type.kind == TypeKind::Tuple
            : place.op == IrOp::Field && place.operands.size() == 1 &&
                  place.operands.front().type.kind == TypeKind::Record;
        const bool scalar = boxed && (((boxed->kind == TypeKind::Bool || boxed->kind == TypeKind::Integer ||
                                        boxed->kind == TypeKind::Float || boxed->kind == TypeKind::String ||
                                        boxed->kind == TypeKind::Char) &&
                                       node.type.name == "&" + boxed->name) ||
                                      boxed->kind == TypeKind::TypeParameter);
        if (!boxed || (boxed->kind != TypeKind::Record && boxed->kind != TypeKind::Tuple && !(component && scalar)))
            return refuse("must have a record's borrow type, or a scalar's for a component of a record");
        if (node.symbol != no_symbol) return refuse("names no binding");
        if (place.type != *boxed) return refuse("must hold the type its borrow type names");
        const auto* root = &place;
        while ((root->op == IrOp::Field || root->op == IrOp::Project) && root->operands.size() == 1 &&
               (root->operands.front().type.kind == TypeKind::Record ||
                root->operands.front().type.kind == TypeKind::Tuple))
            root = &root->operands.front();
        if (root->op == IrOp::Index) {
            if (root->operands.size() != 2) return refuse("has an element without a container and an index");
            const auto& container = root->operands.front().type;
            if ((container.kind != TypeKind::Array && container.kind != TypeKind::List) ||
                container.arguments.size() != 1)
                return refuse("takes an element of something that is not an array or a list");
            if (container.arguments.front() != root->type)
                return refuse("takes an element whose type is not its container's element type");
            if (root->operands[1].type.kind != TypeKind::Integer)
                return refuse("takes an element at an index that is not an integer");
            // The path from the element to the borrowed place passes the
            // checks of any other root: `let` components only, no tuple's
            // element (Types.md, Records).
            if (!program_.records_erased)
                if (const auto reason = unwritable_record_place(place, function))
                    return refuse("takes a place whose record cannot be changed: " + *reason);
            return;
        }
        if (root == &place) return refuse("is neither an element nor a component of a record");
        while (root->op == IrOp::ScopedValue && !root->body.empty()) root = &root->body.back();
        if (root->op != IrOp::Load && root->op != IrOp::Field && root->op != IrOp::Receiver)
            return refuse("takes a component of a value that is not a place");
        if (root->op == IrOp::Load && valid(root->symbol) &&
            (symbol(root->symbol).constant || symbol(root->symbol).name.starts_with("$capture")))
            return refuse("takes a component of a binding that cannot be assigned");
        // A callee changes the record through the borrow (Types.md, Records).
        if (!program_.records_erased)
            if (const auto reason = unwritable_record_place(place, function))
                return refuse("takes a place whose record cannot be changed: " + *reason);
    }

    void check_store(const IrNode& node, Context& context) {
        if (!expect_operands(node, 2, "store")) {
            return;
        }
        const auto& destination = node.operands[0];
        const auto& source = node.operands[1];
        // A `mut` method of a record stores the rebuilt record into its
        // receiver, the caller's place (Types.md, Records).
        const bool mut_receiver = destination.op == IrOp::Receiver && !program_.records_erased &&
                                  destination.type.kind == TypeKind::Record && valid(context.function) &&
                                  has_attribute(symbol(context.function), AttributeId::FunctionMut);
        if (destination.op != IrOp::Load && destination.op != IrOp::Field && destination.op != IrOp::Index &&
            destination.op != IrOp::Pending && !mut_receiver) {
            report(destination.span, "store destination is not a binding, field, or element");
        }
        check_value(destination, context);
        check_value(source, context);
        // A deferred `last` binding receives its value by a store; the
        // frontend checks that it is assigned exactly once.
        if ((destination.op == IrOp::Load || destination.op == IrOp::Field) && valid(destination.symbol) &&
            symbol(destination.symbol).constant && !deferred_binding(symbol(destination.symbol))) {
            const auto& target = symbol(destination.symbol);
            if (target.kind != SymbolKind::Global || !valid(context.function) ||
                !is_static_initializer(symbol(context.function)) || target.owner != symbol(context.function).owner)
                report(destination.span, "store writes to const " + name(destination.symbol));
        }
        require_assignable(source.type, destination.type, node.span, "stored value");
    }

    // A `last` field or record component keeps the value its construction
    // gave it (Types.md, Records; ObjectLifecycle.md, Definite
    // initialization), and lowering relies on that, as a caller's narrowing
    // does across a `mut` call. So lowered NeuraIR stores to one only in the
    // forms lowering emits for its owner's construction:
    //  - a deferred `last` field, a record's `last` component among them, in
    //    an `init` of its own class through `instance`, outside any loop, once
    //    on each path, before `instance` is used as a value (E0445, E0440,
    //    E0593);
    //  - any component of a record only in that record's `init`; elsewhere a
    //    component is changed by storing the record rebuilt;
    //  - a borrowed record, a `mut` method's receiver or the record an `&R`
    //    borrows, only as that rebuild (E0402): an Allocate of the record's
    //    constructor right after a constant local saved the place, each `last`
    //    component read from that local;
    //  - a `mut` call's receiver and a borrow of a component only on a place
    //    whose components on the way are `let`, under a place that can be
    //    assigned (E0402).
    // After specialization the program is the compiler's own: records are
    // tuples and inlining moves a constructor's stores, so this is checked
    // only before records are erased, on NeuraIR as lowered and as .nir holds it.
    struct LastFlow {
        // Whether a path reaches this point, whether `instance` was used as a
        // value on one, and the `last` fields stored on one.
        bool live = true;
        bool escaped = false;
        std::set<SymbolId> assigned{};
    };

    struct LastScope {
        SymbolId function = no_symbol;
        // The class whose `init` the body is.
        SymbolId constructor_of = no_symbol;
        unsigned loops = 0;
        // Whether `instance` was used as a value on a path that leaves a loop
        // being checked by break, continue or return.
        bool loop_escaped = false;
    };

    static void merge(LastFlow& into, const LastFlow& other) {
        if (!other.live) return;
        if (!into.live) {
            into = other;
            return;
        }
        into.escaped = into.escaped || other.escaped;
        into.assigned.insert(other.assigned.begin(), other.assigned.end());
    }

    // The `$value` field of the borrow box `box`, when `box` is one.
    SymbolId box_value_field(const IrType& box) const {
        if (!is_primitive_reference(box) || !valid(box.symbol)) return no_symbol;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id)
            if (program_.symbols[id].owner == box.symbol && program_.symbols[id].kind == SymbolKind::Field &&
                program_.symbols[id].name == "$value")
                return id;
        return no_symbol;
    }

    bool last_field(SymbolId field) const {
        return valid(field) && symbol(field).kind == SymbolKind::Field &&
               (symbol(field).constant || deferred_binding(symbol(field)));
    }

    // Whether two nodes are the same operation on the same operands, wherever
    // they were written.
    static bool same_node(const IrNode& left, const IrNode& right) {
        const auto same = [](const std::vector<IrNode>& a, const std::vector<IrNode>& b) {
            return std::ranges::equal(a, b, [](const IrNode& x, const IrNode& y) { return same_node(x, y); });
        };
        return left.op == right.op && left.symbol == right.symbol && left.text == right.text &&
               left.type == right.type && left.type_arguments == right.type_arguments &&
               same(left.operands, right.operands) && same(left.body, right.body) &&
               same(left.alternative, right.alternative);
    }

    // Why a borrow of `place` or a `mut` call on it cannot change the record
    // there, or nothing when it can (E0402): every component on the way is
    // `let`, under a binding or a field that can be assigned, an element of
    // an array or a list, the record an `&R` borrows, or a `mut` method's
    // receiver.
    std::optional<std::string> unwritable_record_place(const IrNode& place, SymbolId function) const {
        const auto* at = &unscoped(place);
        while (at->op == IrOp::Field && at->operands.size() == 1 && valid(at->symbol) &&
               at->operands.front().type.kind == TypeKind::Record) {
            if (last_field(at->symbol)) return "it is reached through the 'last' component " + name(at->symbol);
            at = &unscoped(at->operands.front());
        }
        switch (at->op) {
        case IrOp::Receiver:
            if (at->type.kind != TypeKind::Record) break;
            if (valid(function) && has_attribute(symbol(function), AttributeId::FunctionMut)) return std::nullopt;
            return std::string("it is the receiver of a method that is not 'mut', a copy of the record");
        case IrOp::Index:
            if (at->operands.size() == 2 && (at->operands.front().type.kind == TypeKind::Array ||
                                              at->operands.front().type.kind == TypeKind::List))
                return std::nullopt;
            break;
        case IrOp::Load: {
            if (!valid(at->symbol) || (!at->operands.empty() && at->operands.front().type.kind != TypeKind::Module))
                break;
            const auto& target = symbol(at->symbol);
            if (target.kind != SymbolKind::Local && target.kind != SymbolKind::Parameter &&
                target.kind != SymbolKind::Global)
                break;
            if (target.constant || deferred_binding(target) || target.name.starts_with("$"))
                return "it is held by " + name(at->symbol) + ", which cannot be assigned";
            return std::nullopt;
        }
        case IrOp::Field: {
            if (!valid(at->symbol) || at->operands.size() != 1) break;
            if (at->symbol == box_value_field(at->operands.front().type)) return std::nullopt;
            if (symbol(at->symbol).kind != SymbolKind::Field) break;
            if (last_field(at->symbol) || !at->text.empty())
                return "it is held by " + name(at->symbol) + ", which cannot be assigned";
            return std::nullopt;
        }
        default:
            break;
        }
        return std::string("it is a value, not a place");
    }

    // Whether `place` is a record that the body borrows from its caller: a
    // `mut` method's receiver, or the record of an `&R` other than in the
    // constructor of its own box.
    bool borrowed_record(const IrNode& place, const LastScope& scope) const {
        if (place.type.kind != TypeKind::Record) return false;
        if (place.op == IrOp::Receiver) return true;
        if (place.op != IrOp::Field || place.operands.size() != 1 || !valid(place.symbol)) return false;
        const auto& box = place.operands.front().type;
        if (place.symbol != box_value_field(box)) return false;
        return !(place.operands.front().op == IrOp::Receiver && valid(scope.function) &&
                 symbol(scope.function).name == "init" && symbol(scope.function).owner == box.symbol);
    }

    void check_last_stores(const IrBody& body, SymbolId function) {
        LastScope scope{function};
        if (valid(function) && symbol(function).name == "init" && valid(symbol(function).owner) &&
            symbol(symbol(function).owner).kind == SymbolKind::Class)
            scope.constructor_of = symbol(function).owner;
        LastFlow flow;
        last_region(body.instructions, flow, scope);
    }

    void last_region(const std::vector<IrNode>& region, LastFlow& flow, LastScope& scope) {
        const IrNode* previous = nullptr;
        for (const auto& node : region) {
            last_node(node, previous, flow, scope);
            previous = &node;
        }
    }

    void last_operands(const IrNode& node, LastFlow& flow, LastScope& scope) {
        for (const auto& operand : node.operands) last_node(operand, nullptr, flow, scope);
    }

    // Visits `node` in evaluation order; `previous` is the statement before
    // it in its region, if any.
    void last_node(const IrNode& node, const IrNode* previous, LastFlow& flow, LastScope& scope) {
        // A constructor runs on a new object, by an allocation, as the first
        // statement of a derived constructor (E0509), or as a closure's
        // environment is made; named by any other operation, a call of it
        // would store a `last` field of a constructed one.
        if (class_constructor(node.symbol) && node.op != IrOp::Allocate && node.op != IrOp::BaseInitialize &&
            node.op != IrOp::MakeClosure) {
            const bool call = node.op == IrOp::Call || node.op == IrOp::VirtualCall ||
                              node.op == IrOp::ExternalCall || node.op == IrOp::ConformanceCall;
            report(node.span, std::string(call ? "a call of the constructor " : "a use of the constructor ") +
                                  name(node.symbol) +
                                  (valid(scope.function) ? " in " + name(scope.function) : std::string()) +
                                  ": a constructor runs only on a new object");
        }
        switch (node.op) {
        case IrOp::Receiver:
            flow.escaped = true;
            return;
        case IrOp::Field:
            // Reading a field of `instance` leaves it where it is.
            if (node.operands.size() == 1 && node.operands.front().op == IrOp::Receiver) return;
            last_operands(node, flow, scope);
            return;
        case IrOp::BaseInitialize:
            // `super.init(...)` runs on `instance` before the class's fields.
            for (std::size_t i = 0; i < node.operands.size(); ++i)
                if (i != 0 || node.operands[i].op != IrOp::Receiver) last_node(node.operands[i], nullptr, flow, scope);
            return;
        case IrOp::Store:
            if (node.operands.size() != 2) return;
            // The destination's holder and indices, then the value.
            if (node.operands[0].op == IrOp::Field) last_node(node.operands[0], nullptr, flow, scope);
            else last_operands(node.operands[0], flow, scope);
            last_node(node.operands[1], nullptr, flow, scope);
            last_store(node, previous, flow, scope);
            return;
        case IrOp::Branch:
        case IrOp::SelectValue: {
            last_operands(node, flow, scope);
            auto other = flow;
            last_region(node.body, flow, scope);
            last_region(node.alternative, other, scope);
            merge(flow, other);
            return;
        }
        case IrOp::ShortCircuit:
        case IrOp::ComparisonChain: {
            last_operands(node, flow, scope);
            const auto skipped = flow;
            last_region(node.body, flow, scope);
            merge(flow, skipped);
            return;
        }
        case IrOp::Loop: {
            last_operands(node, flow, scope);
            const bool outer = scope.loop_escaped;
            scope.loop_escaped = false;
            ++scope.loops;
            auto inside = flow;
            last_region(node.body, inside, scope);
            last_region(node.alternative, inside, scope);
            // The condition is tested again after each iteration.
            last_operands(node, inside, scope);
            --scope.loops;
            flow.escaped = flow.escaped || inside.escaped || scope.loop_escaped;
            flow.assigned.insert(inside.assigned.begin(), inside.assigned.end());
            scope.loop_escaped = outer || scope.loop_escaped;
            return;
        }
        case IrOp::Call:
        case IrOp::VirtualCall:
            // A `mut` method borrows its receiver, the caller's place (E0402).
            if (valid(node.symbol) && has_attribute(symbol(node.symbol), AttributeId::FunctionMut) &&
                !node.operands.empty())
                if (const auto reason = unwritable_record_place(node.operands.front(), scope.function))
                    report(node.span, "the receiver of the 'mut' method " + name(node.symbol) +
                                          (valid(scope.function) ? " in " + name(scope.function) : std::string()) +
                                          " is not a writable place: " + *reason);
            last_operands(node, flow, scope);
            return;
        case IrOp::Return:
        case IrOp::Break:
        case IrOp::Continue:
        case IrOp::Fail:
        case IrOp::TrapMessage:
            last_operands(node, flow, scope);
            last_region(node.body, flow, scope);
            last_region(node.alternative, flow, scope);
            if (scope.loops > 0 && flow.escaped) scope.loop_escaped = true;
            flow.live = false;
            return;
        default:
            last_operands(node, flow, scope);
            last_region(node.body, flow, scope);
            last_region(node.alternative, flow, scope);
            return;
        }
    }

    void last_store(const IrNode& store, const IrNode* previous, LastFlow& flow, const LastScope& scope) {
        const auto& destination = store.operands[0];
        const auto where = valid(scope.function) ? " in " + name(scope.function) : std::string(" outside a function");
        if (destination.op == IrOp::Field && destination.operands.size() == 1 && valid(destination.symbol) &&
            symbol(destination.symbol).kind == SymbolKind::Field) {
            const auto field = destination.symbol;
            const auto owner = symbol(field).owner;
            const bool component = record_declaration(program_, owner);
            const bool last = last_field(field);
            const bool constructing = scope.constructor_of == owner && valid(owner) &&
                                      unscoped(destination.operands.front()).op == IrOp::Receiver;
            if ((component || last) && !constructing) {
                report(store.span, component
                    ? "a record's component is stored only by its record's constructor, and " + name(field) +
                          " is stored" + where
                    : "the 'last' field " + name(field) + " is stored outside a constructor of its class" + where);
            } else if (last) {
                if (scope.loops > 0)
                    report(store.span, "the 'last' field " + name(field) + " is stored inside a loop" + where);
                else if (flow.live && flow.assigned.contains(field))
                    report(store.span, "the 'last' field " + name(field) + " is stored more than once on a path" + where);
                else if (flow.live && flow.escaped)
                    report(store.span, "the 'last' field " + name(field) + " is stored after 'instance' is used as a value" +
                                           where);
                flow.assigned.insert(field);
            }
        }
        if (borrowed_record(destination, scope)) check_record_rebuild(store, previous, where);
    }

    // A store into a borrowed record is the rebuild that lowering makes of a
    // component store: the place saved in a constant local just before, and
    // the record's constructor given each `last` component from that copy.
    void check_record_rebuild(const IrNode& store, const IrNode* previous, const std::string& where) {
        const auto& place = store.operands[0];
        const auto& source = store.operands[1];
        // The box is held by a binding, so the copy and the store name one
        // record; an `&R` parameter's is a load of it.
        const auto& holder = place.op == IrOp::Field ? place.operands.front() : place;
        const bool held = holder.op == IrOp::Receiver ||
                          (holder.op == IrOp::Load && holder.operands.empty() && valid(holder.symbol));
        const auto saved = held && previous && previous->op == IrOp::Initialize && previous->operands.size() == 1 &&
                                   valid(previous->symbol) && symbol(previous->symbol).kind == SymbolKind::Local &&
                                   symbol(previous->symbol).constant && same_node(previous->operands.front(), place)
            ? previous->symbol : no_symbol;
        if (source.op != IrOp::Allocate || source.type != place.type || saved == no_symbol) {
            report(store.span, "a store into a borrowed record" + where +
                                   " is not the rebuild of its place: a borrowed record is changed one 'let' component "
                                   "at a time");
            return;
        }
        const auto fields = record_fields(program_, place.type.symbol);
        // check_record_construction reports a construction of another shape.
        if (source.operands.size() != fields.size()) return;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (!last_field(fields[i])) continue;
            const auto& operand = source.operands[i];
            const bool copied = operand.op == IrOp::Field && operand.symbol == fields[i] && operand.operands.size() == 1 &&
                                operand.operands.front().op == IrOp::Load && operand.operands.front().symbol == saved &&
                                operand.operands.front().operands.empty();
            if (!copied)
                report(operand.span, "a store into a borrowed record" + where + " changes the 'last' component " +
                                         name(fields[i]));
        }
    }

    // NeuraIR 1.12: a return may leave a scoped value, as the postfix `?`
    // does (docs/design/Matching030.md); break and continue still cannot.
    void check_return(const IrNode& node, Context& context) {
        if (context.function == no_symbol) {
            report(node.span, "return appears outside a function body");
            return;
        }
        const auto& expected = symbol(context.function).type;
        if (expected.kind == TypeKind::Void) {
            expect_operands(node, 0, "return from a void function");
            return;
        }
        if (expect_operands(node, 1, "return")) {
            check_value(node.operands.front(), context);
            require_assignable(node.operands.front().type, expected, node.span, "returned value");
        }
    }

    void check_value(const IrNode& node, Context& context) { check_expression(node, context, false); }

    void check_expression(const IrNode& node, Context& context, bool allow_void) {
        check_node(node);
        if (is_statement(node.op)) {
            report(node.span, "a statement operation appears as an expression");
            return;
        }
        if (node.type.kind == TypeKind::Void && !allow_void) {
            report(node.span, "a void expression is used as a value");
        }
        const bool allows_body = node.op == IrOp::ShortCircuit || node.op == IrOp::ComparisonChain ||
                                 node.op == IrOp::ScopedValue || node.op == IrOp::SelectValue;
        if ((node.op != IrOp::SelectValue && !node.alternative.empty()) || (!allows_body && !node.body.empty())) {
            report(node.span, "expression has a region it does not use");
        }
        for (const auto& operand : node.operands) {
            if (node.op == IrOp::BaseInitialize && &operand == &node.operands.front()) base_receiver_ = &operand;
            check_value(operand, context);
        }
        switch (node.op) {
        case IrOp::ReferencePlace: {
            // `&instance` in a `mut` method passes on the box the method
            // received (Types.md, Records); erasure makes it that box.
            if (node.operands.size() == 1 && unscoped(node.operands.front()).op == IrOp::Receiver) {
                const auto* box = valid(context.function)
                    ? find_attribute(symbol(context.function), AttributeId::FunctionMut) : nullptr;
                const auto& place = unscoped(node.operands.front());
                if (program_.records_erased || !box || box->value.type != node.type || node.symbol != no_symbol ||
                    place.type.kind != TypeKind::Record || record_box_value(node.type.symbol) != place.type)
                    report(node.span, "a borrow of 'instance' is the box of a 'mut' method's own receiver");
                break;
            }
            if (node.operands.size() == 1 && record_view(node)) {
                check_record_view(node, context.function);
                break;
            }
            if (!expect_operands(node, 1, "reference binding") ||
                !check_symbol_kind(node, {SymbolKind::Local, SymbolKind::Parameter, SymbolKind::Global,
                                          SymbolKind::Field}, "reference binding")) break;
            const auto* place = &node.operands.front();
            while (place->op == IrOp::ScopedValue && !place->body.empty()) place = &place->body.back();
            const auto& target = symbol(node.symbol);
            auto referent = target.type;
            if (place->op == IrOp::Field && valid(target.owner) && place->operands.size() == 1) {
                const auto views = nominal_views(program_, place->operands.front().type);
                const auto view = std::ranges::find(views, target.owner, &IrType::symbol);
                if (view != views.end())
                    referent = module_substitute(program_, std::move(referent), symbol(target.owner).generics, view->arguments);
            }
            // A record's box names the record as written; its `$value`
            // holds the record (records are nominal, so two may share a name).
            // So does the box of a type parameter's `&T`.
            const bool record = referent.kind == TypeKind::Record || referent.kind == TypeKind::TypeParameter;
            const auto boxed = record && is_primitive_reference(node.type) && valid(node.type.symbol)
                ? record_box_value(node.type.symbol) : std::optional<IrType>{};
            if (!is_primitive_reference(node.type) ||
                (record ? !boxed || *boxed != referent : node.type.name != "&" + referent.name) ||
                target.constant || deferred_binding(target) || target.name.starts_with("$capture") ||
                (place->op != IrOp::Load && place->op != IrOp::Field) || place->symbol != node.symbol ||
                place->type != referent ||
                (place->op == IrOp::Field && place->operands.size() == 1 &&
                 place->operands.front().type.kind == TypeKind::Record) ||
                (referent.kind != TypeKind::Bool && referent.kind != TypeKind::Integer &&
                 referent.kind != TypeKind::Float && referent.kind != TypeKind::String &&
                 referent.kind != TypeKind::Char && !record)) {
                report(node.span, "a primitive reference must bind to matching mutable storage");
            }
            break;
        }
        case IrOp::ValueEquals:
        case IrOp::ValueHash:
        case IrOp::ValueText: {
            const bool equality = node.op == IrOp::ValueEquals;
            if (expect_operands(node, equality ? 2 : 1, "value member") && equality) {
                require_assignable(node.operands[1].type, node.operands[0].type, node.span, "equals argument");
                // A structural `==` compares only the parts `==` compares
                // (uncompared_part, the rule lowering refuses E0413 by). A
                // type parameter is checked where specialization gives it
                // its argument.
                if (node.text == "==")
                    for (const auto& operand : node.operands)
                        if (const auto part = uncompared_part(program_, operand.type)) {
                            report(node.span, "a structural '==' compares " + describe(operand.type) +
                                                  ", which holds " + uncompared_part_name(program_, *part) +
                                                  " that '==' does not compare");
                            break;
                        }
            }
            const auto expected = equality ? IrType{TypeKind::Bool, "bool", no_symbol, {}} :
                node.op == IrOp::ValueHash ? IrType{TypeKind::Integer, "uint32", no_symbol, {}} :
                IrType{TypeKind::String, "string", no_symbol, {}};
            if (node.type != expected) report(node.span, "value member has an invalid result type");
            break;
        }
        case IrOp::Nil:
            expect_operands(node, 0, "nil");
            if (!nil_type(program_, node.type))
                report(node.span, "nil must have a class or interface type, not " + describe(node.type) +
                                      (node.type.kind == TypeKind::TypeParameter
                                           ? "; an absent value of a type parameter is the None of its optional"
                                           : ""));
            break;
        case IrOp::AnyPack:
            // A type parameter's value is checked on the specialized program.
            if (expect_operands(node, 1, "any pack") && !any_holdable(node.operands.front().type) &&
                node.operands.front().type.kind != TypeKind::TypeParameter)
                report(node.span, "any pack requires a value that an any can hold, not " +
                                  describe(node.operands.front().type));
            if (node.type.kind != TypeKind::Any) report(node.span, "any pack must produce an any");
            break;
        case IrOp::AnyTag:
            if (expect_operands(node, 1, "any tag") && node.operands.front().type.kind != TypeKind::Any)
                report(node.span, "any tag requires an any");
            if (node.type != IrType{TypeKind::Integer, "uint32", no_symbol, {}}) report(node.span, "any tag must produce uint32");
            break;
        case IrOp::AnyUnpack: {
            if (!expect_operands(node, 1, "any unpack")) break;
            const auto tag = any_tag(node.type);
            if (!tag || (node.type.kind == TypeKind::Object && !class_reference(node.type))) {
                report(node.span, "any unpack must produce a value that an any can hold");
                break;
            }
            // A reference unpacks as the root class; the class test or cast
            // that follows names the class.
            if (node.type.kind == TypeKind::Object &&
                (symbol(node.type.symbol).name != "$class" || symbol(node.type.symbol).kind != SymbolKind::Class ||
                 !node.type.arguments.empty())) {
                report(node.span, "any unpack of a reference has type " + describe(node.type) +
                                      ", expected the root class");
                break;
            }
            const auto& source = node.operands.front();
            const bool local = source.op == IrOp::Load && source.operands.empty() && valid(source.symbol) &&
                               symbol(source.symbol).kind == SymbolKind::Local && symbol(source.symbol).constant &&
                               source.type.kind == TypeKind::Any;
            if (!local) {
                report(node.span, "any unpack must read a constant local of type any");
                break;
            }
            if (std::ranges::find(any_tags_, std::pair{source.symbol, *tag}) == any_tags_.end())
                report(node.span, "any unpack of " + name(source.symbol) + " as " + describe(node.type) +
                                  " is not inside a region selected by a test of its tag " + std::to_string(*tag));
            break;
        }
        case IrOp::ClassHash:
        case IrOp::ClassText:
        case IrOp::ClassCast:
        case IrOp::ClassIs: {
            if (expect_operands(node, 1, "class operation") && !class_reference(node.operands.front().type))
                report(node.span, "class operation requires a class reference");
            if (node.op == IrOp::ClassCast && !class_reference(node.type))
                report(node.span, "class cast must produce a class reference");
            if (node.op == IrOp::ClassIs) {
                expect_type(node, TypeKind::Bool, "class test");
                if (node.type_arguments.size() != 1 || !class_reference(node.type_arguments.front()))
                    report(node.span, "class test must name a class reference type");
            } else if (node.op == IrOp::ClassHash && node.type != IrType{TypeKind::Integer, "uint32", no_symbol, {}}) {
                report(node.span, "class hash must produce uint32");
            } else if (node.op == IrOp::ClassText) {
                expect_type(node, TypeKind::String, "class text");
            }
            break;
        }
        case IrOp::Load: check_load(node, context); break;
        case IrOp::Field:
            if (program_.records_erased && node.operands.size() == 1 &&
                node.operands.front().type.kind == TypeKind::Record)
                report(node.span, "a record's component is read by projection once records are erased");
            check_symbol_kind(node, {SymbolKind::Field}, "field");
            if (node.operands.size() > 1) {
                report(node.span, "field access has more than one receiver");
            }
            if (node.operands.empty()) report(node.span, "field access has no receiver");
            else if (node.operands.size() == 1) check_member_receiver(node, node.operands.front(), "field");
            break;
        case IrOp::Index:
            if (expect_operands(node, 2, "index")) {
                check_element_access(node, node.operands[0], node.operands[1]);
                if (is_collection(node.operands[0].type) && node.type != node.operands[0].type.arguments.front()) {
                    report(node.span, "index result has type " + describe(node.type) +
                                      ", expected the element type");
                }
            }
            break;
        case IrOp::Reference:
            expect_operands(node, 0, "reference");
            if (module_parameter(program_, node.symbol)) {
                if (node.type != symbol(node.symbol).type &&
                    (node.type.kind != TypeKind::ModuleHandle || node.type.symbol != symbol(node.symbol).bound->symbol))
                    report(node.span, "module parameter reference has the wrong type");
            } else {
                check_symbol_kind(node, {SymbolKind::Variant, SymbolKind::Module, SymbolKind::Import,
                                         SymbolKind::Class, SymbolKind::Interface, SymbolKind::Alias, SymbolKind::Enum},
                                  "reference");
            }
            if (node.type.kind == TypeKind::ModuleHandle && !module_parameter(program_, node.symbol) &&
                (!module_scope(node.symbol) || incomplete_modules_.contains(node.symbol) ||
                 !symbol(node.symbol).generics.empty() || !module_derives(program_, node.symbol, node.type.symbol)))
                report(node.span, "a module handle must refer to a provider of its contract");
            if (valid(node.symbol) && symbol(node.symbol).kind == SymbolKind::Variant &&
                (node.type.kind != TypeKind::Enum || node.type.symbol != symbol(node.symbol).owner ||
                 has_enum_payload(program_, symbol(node.symbol).owner)))
                report(node.span, "a payload enum value requires a variant constructor");
            break;
        case IrOp::Receiver:
            expect_operands(node, 0, "receiver");
            if (check_symbol_kind(node, {SymbolKind::Class, SymbolKind::Interface, SymbolKind::Module}, "receiver"))
                check_receiver(node, context);
            break;
        case IrOp::Collection:
            if (!is_collection(node.type)) {
                report(node.span, "collection literal has type " + describe(node.type));
                break;
            }
            if (node.type.kind == TypeKind::Array && !node.type.name.empty() &&
                node.type.name != std::to_string(node.operands.size()))
                report(node.span, "collection literal length differs from its fixed array type");
            for (const auto& element : node.operands) {
                require_assignable(element.type, node.type.arguments.front(), element.span, "element");
            }
            break;
        case IrOp::RepeatCollection:
            if (!is_collection(node.type)) {
                report(node.span, "repeated collection requires an array or list result");
                break;
            }
            if (expect_operands(node, 2, "repeated collection")) {
                const IrType length{TypeKind::Integer, "uint64", no_symbol, {}};
                require_assignable(node.operands[0].type, length, node.operands[0].span, "length");
                require_assignable(node.operands[1].type, node.type.arguments.front(),
                                   node.operands[1].span, "element");
            }
            break;
        case IrOp::Tuple: {
            if (node.type.kind == TypeKind::Table) {
                if (node.type.arguments.size() == 2 &&
                    expect_operands(node, table_size(program_, node.type.arguments.front()), "table construction"))
                    for (const auto& entry : node.operands)
                        require_assignable(entry.type, node.type.arguments.back(), entry.span, "table entry");
                break;
            }
            // After erase_value_records a record is built as a tuple of
            // its components (value_record.hpp).
            const bool record = node.type.kind == TypeKind::Record && program_.records_erased;
            if (record && !record_declaration(program_, node.type.symbol)) {
                report(node.span, "tuple construction of a record type that names no record");
                break;
            }
            const auto parts = aggregate_parts(program_, node.type);
            if ((node.type.kind != TypeKind::Tuple && !record) ||
                !expect_operands(node, parts.size(), "tuple construction")) {
                if (node.type.kind != TypeKind::Tuple && !record)
                    report(node.span, "tuple construction needs a tuple type");
                break;
            }
            for (std::size_t i = 0; i < node.operands.size(); ++i)
                require_assignable(node.operands[i].type, parts[i], node.operands[i].span, "tuple element");
            break;
        }
        case IrOp::Project:
        case IrOp::EnumProject:
            check_projection(node);
            break;
        case IrOp::EnumConstruct:
            check_enum_construct(node);
            break;
        case IrOp::EnumTag:
            if (expect_operands(node, 1, "enum tag")) {
                const auto& type = node.operands.front().type;
                // A fieldless enum's tag is its value (a table lookup reads it).
                if (type.kind != TypeKind::Enum)
                    report(node.span, "enum tag requires an enum");
            }
            if (node.type != IrType{TypeKind::Integer, "uint32", no_symbol, {}})
                report(node.span, "enum tag result must be uint32");
            break;
        case IrOp::Integer: check_integer_literal(node); break;
        case IrOp::Float:
            expect_operands(node, 0, "float literal");
            expect_type(node, TypeKind::Float, "float literal");
            break;
        case IrOp::String:
            expect_operands(node, 0, "string literal");
            expect_type(node, TypeKind::String, "string literal");
            break;
        case IrOp::Boolean:
            expect_operands(node, 0, "boolean literal");
            expect_type(node, TypeKind::Bool, "boolean literal");
            if (node.text != "true" && node.text != "false") {
                report(node.span, "boolean literal is spelled '" + node.text + "'");
            }
            break;
        case IrOp::Unary: check_unary(node); break;
        case IrOp::Binary: check_binary(node); break;
        case IrOp::ShortCircuit: check_short_circuit(node, context); break;
        case IrOp::ComparisonChain: check_comparison_chain(node, context); break;
        case IrOp::TextLength:
        case IrOp::TextByteAt:
        case IrOp::TextSlice:
        case IrOp::TextFromUtf8:
        case IrOp::TextEqual:
            check_text_operation(node);
            break;
        case IrOp::TypeOf: {
            const IrType parts{TypeKind::Tuple, {}, no_symbol,
                               {IrType{TypeKind::Integer, "int32", no_symbol, {}},
                                IrType{TypeKind::String, "string", no_symbol, {}},
                                IrType{TypeKind::String, "string", no_symbol, {}}}};
            if (node.type != parts) report(node.span, "typeof yields [int32, string, string]");
            if (node.operands.size() > 1 || (node.operands.empty() && node.type_arguments.size() != 1))
                report(node.span, "typeof takes one operand or one type argument");
            break;
        }
        case IrOp::ConcatText:
            if (node.operands.size() < 2) report(node.span, "a text concatenation needs at least two operands");
            for (const auto& operand : node.operands)
                require_assignable(operand.type, IrType{TypeKind::String, "string", no_symbol, {}}, operand.span, "text concatenation operand");
            if (node.type.kind != TypeKind::String) report(node.span, "a text concatenation yields a string");
            break;
        case IrOp::ReinterpretFloat:
            if (expect_operands(node, 1, "float bit reinterpretation")) {
                const auto& source = node.operands.front().type;
                if (float_bits_type(source) != std::optional{node.type} &&
                    float_bits_type(node.type) != std::optional{source})
                    report(node.span, "float bit reinterpretation requires an unsigned integer of the same width");
            }
            break;
        case IrOp::ScopedValue:
            check_scoped_value(node, context, allow_void);
            break;
        case IrOp::Pending:
            expect_operands(node, 0, "pending");
            if (!context.return_list || !valid(context.function) ||
                symbol(context.function).type.kind == TypeKind::Void) {
                report(node.span, "pending appears outside a cleanup's return list");
            } else if (node.type != symbol(context.function).type) {
                report(node.span, "pending has type " + describe(node.type) + ", not the function's result type " +
                                  describe(symbol(context.function).type));
            }
            break;
        case IrOp::SelectValue:
            check_select_value(node, context);
            break;
        case IrOp::Call:
            if (check_symbol_kind(node, {SymbolKind::Function}, "call") &&
                (symbol(node.symbol).external || !symbol(node.symbol).has_body)) {
                report(node.span, "direct call targets " + name(node.symbol) + ", which has no body");
            }
            check_arity(node, 0);
            check_type_arguments(node);
            break;
        case IrOp::MakeClosure:
            check_make_closure(node);
            break;
        case IrOp::Spawn:
            check_spawn(node, context);
            break;
        case IrOp::SchedulerCall:
            check_scheduler_call(node);
            break;
        case IrOp::CallClosure:
            check_call_closure(node);
            break;
        case IrOp::VirtualCall:
            if (check_symbol_kind(node, {SymbolKind::Function}, "virtual call") &&
                symbol(node.symbol).external) {
                report(node.span, "virtual call targets external function " + name(node.symbol));
            }
            check_arity(node, 1);
            check_type_arguments(node);
            if (!node.operands.empty()) check_member_receiver(node, node.operands.front(), "virtual call");
            break;
        case IrOp::ConformanceCall:
            check_conformance_call(node);
            break;
        case IrOp::ExternalCall:
            if (check_symbol_kind(node, {SymbolKind::Function}, "external call") &&
                !symbol(node.symbol).external) {
                report(node.span, "external call targets non-external function " + name(node.symbol));
            }
            check_arity(node, 0);
            break;
        case IrOp::BaseInitialize:
            expect_type(node, TypeKind::Void, "base initialization");
            if (&node != base_start_)
                report(node.span, "a base initialization is not the first statement of a derived constructor");
            if (node.operands.empty() || node.operands.front().op != IrOp::Receiver) {
                report(node.span, "base initialization needs a receiver operand");
            }
            if (check_constructor(node, "base initialization")) {
                check_arity(node, 1);
                if (valid(node.symbol)) {
                    const auto receiver = node.operands.empty() ? no_symbol : node.operands.front().symbol;
                    if (!valid(context.function) || !valid(receiver) || symbol(receiver).kind != SymbolKind::Class ||
                        symbol(context.function).owner != receiver || symbol(context.function).name != "init" ||
                        symbol(receiver).base != symbol(node.symbol).owner) {
                        report(node.span, "base initialization requires a constructor of the direct base");
                    }
                }
            }
            break;
        case IrOp::Allocate:
            if (node.type.kind == TypeKind::Record) {
                if (program_.records_erased) report(node.span, "a record is built as a tuple once records are erased");
                else check_record_construction(node);
                break;
            }
            expect_type(node, TypeKind::Object, "allocation");
            if (const auto allocated = valid(node.symbol) ? symbol(node.symbol).owner : node.type.symbol;
                valid(allocated) && closure_environment(symbol(allocated)) &&
                !function_value_class(symbol(allocated).base))
                report(node.span, "an allocation makes the closure environment " + name(allocated) +
                                      ", which only a closure construction makes");
            if (node.symbol == no_symbol && valid(node.type.symbol) &&
                symbol(node.type.symbol).kind == SymbolKind::Class) {
                // What `new D()` gives for a D that declares no constructor;
                // the converter runs the first constructor without
                // parameters up the chain (ConstructorChains).
                if (const auto needs = chains_.blocking(node.type.symbol); needs != no_symbol)
                    report(node.span, "an allocation without a constructor reaches " + name(needs) +
                                          ", whose constructors all take arguments");
            }
            if (check_constructor(node, "allocation")) {
                check_arity(node, 0);
                if (valid(node.symbol)) {
                    const auto owner = symbol(node.symbol).owner;
                    if (owner != node.type.symbol && !assignable(symbol(owner).type, node.type)) {
                        report(node.span, "allocation has a constructor for an incompatible class");
                    }
                }
            }
            break;
        case IrOp::RetainCellStorage:
            if (!trusted_pointer_declaration(program_, context.owner))
                report(node.span, "retention of Cell storage requires the trusted pointer implementation");
            if (expect_operands(node, 1, "retain Cell storage") &&
                (node.type != node.operands[0].type || node.type.kind != TypeKind::Object ||
                 !cell_class(program_, node.type.symbol)))
                report(node.span, "retention needs a Cell operand and yields that same Cell type");
            break;
        case IrOp::RegisterSoftCell:
            if (!trusted_pointer_declaration(program_, context.owner))
                report(node.span, "registration of a soft cell requires the trusted pointer implementation");
            if (expect_operands(node, 1, "register a soft cell") &&
                (node.type != node.operands[0].type || node.type.kind != TypeKind::Object))
                report(node.span, "registration yields its object operand");
            else if (!node.operands.empty() && !soft_cell_shape(node.type))
                report(node.span, "a soft cell is an object of three fields: an object reference and two bools");
            break;
        case IrOp::RetainObjectStorage:
            if (!trusted_pointer_declaration(program_, context.owner))
                report(node.span, "retention of object storage requires the trusted pointer implementation");
            if (expect_operands(node, 1, "retain object storage") && node.type != node.operands[0].type)
                report(node.span, "retention yields the type of its operand");
            break;
        case IrOp::Length:
            if (expect_operands(node, 1, "length") && !is_collection(node.operands.front().type)) {
                report(node.span, "length requires an array or list");
            }
            expect_type(node, TypeKind::Integer, "length");
            break;
        case IrOp::Append:
            if (expect_operands(node, 2, "append")) {
                const auto& list = node.operands[0].type;
                if (list.kind != TypeKind::List || list.arguments.size() != 1) {
                    report(node.span, "append requires a list");
                } else {
                    require_assignable(node.operands[1].type, list.arguments.front(), node.span, "appended value");
                }
            }
            break;
        case IrOp::Convert:
            if (expect_operands(node, 1, "conversion")) {
                const auto& from = node.operands.front().type;
                const auto numeric = [](const IrType& t) {
                    return t.kind == TypeKind::Integer || t.kind == TypeKind::Float;
                };
                // A character and its code point convert both ways; lowering
                // checks the code point first (lowering_char.inc).
                const IrType code_point{TypeKind::Integer, "uint32", no_symbol, {}};
                const bool character = (from.kind == TypeKind::Char && node.type == code_point) ||
                                       (node.type.kind == TypeKind::Char && from == code_point);
                if (!character && (!numeric(node.type) || !(numeric(from) || (from.kind == TypeKind::Enum &&
                                                                !has_enum_payload(program_, from.symbol) &&
                                                                node.type.kind == TypeKind::Integer)))) {
                    report(node.span, "cannot convert " + describe(from) + " to " + describe(node.type));
                }
            }
            break;
        case IrOp::CollectionVersion:
            if (expect_operands(node, 1, "collection version") &&
                node.operands.front().type.kind != TypeKind::List) {
                report(node.span, "collection version requires a list");
            }
            if (node.type != IrType{TypeKind::Integer, "uint64", no_symbol, {}}) {
                report(node.span, "collection version has type " + describe(node.type) + ", expected uint64");
            }
            break;
        case IrOp::RemoveAt:
            if (expect_operands(node, 2, "remove_at")) {
                if (node.operands[0].type.kind != TypeKind::List) {
                    report(node.span, "remove_at requires a list");
                }
                expect_type(node.operands[1], TypeKind::Integer, "list index");
            }
            break;
        default:
            break;
        }
        check_stated_type(node);
    }

    // The receiver of the base initialization being checked: it is typed as
    // the base it initializes and is not a value.
    const IrNode* base_receiver_ = nullptr;

    // A member is reached through a receiver that has the member's owner
    // among its nominal views: the converter reads and writes a field, and
    // dispatches a method, by its index in the owner, whatever object the
    // receiver holds.
    // A record's construction (value_record.hpp): its header constructor,
    // one argument per component, each of the component's type.
    void check_record_construction(const IrNode& node) {
        if (!record_declaration(program_, node.type.symbol)) {
            report(node.span, "a construction of " + describe(node.type) + ", which is not a record");
            return;
        }
        if (!valid(node.symbol) || symbol(node.symbol).owner != node.type.symbol || symbol(node.symbol).name != "init") {
            report(node.span, "a record's construction names its record's constructor");
            return;
        }
        const auto components = record_component_types(program_, node.type);
        if (node.operands.size() != components.size()) {
            report(node.span, "a construction of " + describe(node.type) + " has " +
                                  std::to_string(node.operands.size()) + " component(s), expected " +
                                  std::to_string(components.size()));
            return;
        }
        for (std::size_t i = 0; i < components.size(); ++i)
            require_assignable(node.operands[i].type, components[i], node.operands[i].span, "component");
    }

    void check_member_receiver(const IrNode& node, const IrNode& receiver, std::string_view what) {
        if (!valid(node.symbol)) return;
        const auto owner = symbol(node.symbol).owner;
        if (!valid(owner)) return;
        const auto kind = symbol(owner).kind;
        if (kind == SymbolKind::Module && !is_static_scope(symbol(owner))) {
            const auto contract = receiver.type.kind == TypeKind::ModuleHandle || receiver.type.kind == TypeKind::Module
                ? receiver.type.symbol : module_parameter(program_, receiver.type.symbol)
                ? symbol(receiver.type.symbol).bound->symbol : no_symbol;
            if (!module_derives(program_, contract, owner))
                report(node.span, std::string(what) + " has a receiver outside its module contract");
            return;
        }
        if (kind != SymbolKind::Class && kind != SymbolKind::Interface) return;
        if (!view_arguments(owner, receiver.type))
            report(node.span, std::string(what) + " of " + name(node.symbol) + " has a receiver of type " +
                                  describe(receiver.type) + ", which is not a " + name(owner));
    }

    // The receiver of a body is the object or module whose member the body
    // is: it names the body's owner or one of the owner's views, and its type
    // is one the owner is assignable to (a base, an interface, or the
    // function type of a closure environment).
    void check_receiver(const IrNode& node, const Context& context) {
        auto self = valid(context.function) ? symbol(context.function).owner : context.owner;
        while (valid(self) && is_static_scope(symbol(self))) self = symbol(self).owner;
        if (!valid(self)) {
            report(node.span, "a receiver appears outside a member body");
            return;
        }
        const auto views = nominal_views(program_, symbol(self).type);
        if (self != node.symbol && std::ranges::find(views, node.symbol, &IrType::symbol) == views.end())
            report(node.span, "the receiver of " + name(self) + "'s body names " + name(node.symbol));
        // The environment of a function value states its receiver as the
        // function type of its `$invoke`, which every MakeClosure of it
        // states too (check_make_closure); after specialization that type
        // is the class's base (IrProgram::instances) and `assignable` decides.
        const bool closure_value = is_function_value(node.type) && invoked_as(self, node.type);
        if (!closure_value && !assignable(symbol(self).type, node.type))
            report(node.span, "the receiver of " + name(self) + "'s body has type " + describe(node.type));
    }

    // Whether `cls` is the environment of a function value of type `type`:
    // it has an `$invoke` with that signature, which every MakeClosure of
    // it states (check_make_closure) and which specialization makes the
    // class's base (`$signature`, IrProgram::instances).
    bool invoked_as(SymbolId cls, const IrType& type) const {
        const auto found = invokes_.find(cls);
        if (found == invokes_.end() || !is_function_value(type)) return false;
        const auto& method = symbol(found->second);
        if (method.parameters.size() + 1 != type.arguments.size() || method.type != type.arguments.back()) return false;
        for (std::size_t i = 0; i < method.parameters.size(); ++i)
            if (!valid(method.parameters[i]) || symbol(method.parameters[i]).type != type.arguments[i]) return false;
        return true;
    }

    // The type arguments of `owner`'s generics in a value of type `type`,
    // when one of its views is `owner`.
    std::optional<std::vector<IrType>> view_arguments(SymbolId owner, const IrType& type) const {
        for (const auto& view : nominal_views(program_, type))
            if (view.symbol == owner) return view.arguments;
        return std::nullopt;
    }

    // A node whose value comes from a declaration states the type that
    // declaration gives, through its receiver's view and its type arguments:
    // a field, a call of each kind, a global, a receiver. Append and
    // remove_at give nothing.
    void check_stated_type(const IrNode& node) {
        const IrType void_type{TypeKind::Void, "void", no_symbol, {}};
        const auto through_owner = [&](IrType type, SymbolId owner, const IrNode* receiver) {
            if (!valid(owner) || !receiver) return type;
            if (symbol(owner).kind == SymbolKind::Module) {
                const auto& qualifier = receiver->type;
                if (qualifier.kind == TypeKind::Module) {
                    if (qualifier.symbol == owner && !symbol(owner).generics.empty())
                        return module_substitute(program_, std::move(type), symbol(owner).generics, qualifier.arguments);
                    return provider_type(program_, std::move(type), qualifier.symbol);
                }
                if (qualifier.kind == TypeKind::ModuleHandle || module_parameter(program_, qualifier.symbol)) {
                    const auto base = qualifier.kind == TypeKind::ModuleHandle ? qualifier.symbol
                                                                           : symbol(qualifier.symbol).bound->symbol;
                    const auto project = [&](const auto& self, IrType& part) -> void {
                        if (module_alias(program_, part) && valid(receiver->symbol)) {
                            auto actual = provider_type(program_, part, base);
                            part = module_alias(program_, actual) ? project_family(program_, receiver->symbol, actual)
                                                                 : std::move(actual);
                            return;
                        }
                        for (auto& nested : part.arguments) self(self, nested);
                    };
                    project(project, type);
                }
                return type;
            }
            if (symbol(owner).generics.empty()) return type;
            if (const auto arguments = view_arguments(owner, receiver->type))
                return module_substitute(program_, std::move(type), symbol(owner).generics, *arguments);
            return type;
        };
        const IrNode* receiver = node.operands.empty() ? nullptr : &node.operands.front();
        std::optional<IrType> given;
        std::string_view role;
        std::string_view source = "its declaration";
        switch (node.op) {
        case IrOp::Field:
            if (!valid(node.symbol) || symbol(node.symbol).kind != SymbolKind::Field) return;
            given = through_owner(symbol(node.symbol).type, symbol(node.symbol).owner, receiver);
            role = "field";
            break;
        case IrOp::Call:
        case IrOp::VirtualCall:
        case IrOp::ExternalCall: {
            if (!valid(node.symbol) || symbol(node.symbol).kind != SymbolKind::Function) return;
            const auto& function = symbol(node.symbol);
            given = module_substitute(program_, function.type, function.generics, node.type_arguments);
            // A starting binding's call yields the request's uint64 handle,
            // which an allocation of the Started<T> its declaration gives
            // wraps (lowering, NeuraIR 1.20); the converter makes the call
            // yield the handle whatever type the node states.
            if (node.op == IrOp::ExternalCall && started_binding(function)) {
                const IrType handle{TypeKind::Integer, "uint64", no_symbol, {}};
                if (node.type != handle)
                    report(node.span, "external call of the starting host binding '" + function.name + "' has type " +
                                          describe(node.type) +
                                          ", but it yields the request's uint64 handle, which an allocation of " +
                                          describe(*given) + " must wrap");
                return;
            }
            if (node.op == IrOp::VirtualCall) given = through_owner(std::move(*given), function.owner, receiver);
            role = node.op == IrOp::Call ? "call" : node.op == IrOp::VirtualCall ? "virtual call" : "external call";
            break;
        }
        case IrOp::ConformanceCall: {
            if (!valid(node.symbol) || node.type_arguments.size() != 1 || !valid(symbol(node.symbol).owner)) return;
            const auto interface = symbol(symbol(node.symbol).owner).owner;
            if (!valid(interface)) return;
            given = symbol(node.symbol).type;
            if (const auto arguments = view_arguments(interface, node.type_arguments.front()))
                given = substitute_type(std::move(*given), symbol(interface).generics, *arguments);
            role = "conformance call";
            break;
        }
        case IrOp::Load:
            if (!valid(node.symbol) || symbol(node.symbol).kind != SymbolKind::Global) return;
            {
                auto owner = symbol(node.symbol).owner;
                if (valid(owner) && is_static_scope(symbol(owner))) owner = symbol(owner).owner;
                given = through_owner(symbol(node.symbol).type, owner, receiver);
            }
            role = "global";
            break;
        case IrOp::Receiver:
            if (&node == base_receiver_ || !valid(node.symbol)) return;
            given = symbol(node.symbol).type;
            role = "receiver";
            break;
        case IrOp::Append:
        case IrOp::RemoveAt:
            given = void_type;
            role = node.op == IrOp::Append ? "append" : "remove_at";
            source = "the operation";
            break;
        default:
            return;
        }
        if (node.type != *given)
            report(node.span, std::string(role) + " has type " + describe(node.type) + ", but " + std::string(source) +
                                  " gives " + describe(*given));
    }

    bool check_symbol_kind(const IrNode& node, std::initializer_list<SymbolKind> kinds,
                           std::string_view operation) {
        if (!valid(node.symbol)) {
            report(node.span, std::string(operation) + " refers to missing symbol " + name(node.symbol));
            return false;
        }
        if (std::ranges::find(kinds, symbol(node.symbol).kind) == kinds.end()) {
            report(node.span, std::string(operation) + " refers to " + name(node.symbol) +
                              ", which has the wrong kind");
            return false;
        }
        return true;
    }

    // A call of a static requirement (docs/design/Records030.md) names a
    // bodyless static function of an interface and goes through a type
    // parameter that a bound of that interface constrains. Specialization
    // replaces every one that runs, so one through a concrete type is left
    // over.
    void check_conformance_call(const IrNode& node) {
        if (!check_symbol_kind(node, {SymbolKind::Function}, "conformance call")) return;
        const auto& requirement = symbol(node.symbol);
        const auto scope = requirement.owner;
        if (requirement.has_body || requirement.external || !valid(scope) || !is_static_scope(symbol(scope)) ||
            !valid(symbol(scope).owner) || symbol(symbol(scope).owner).kind != SymbolKind::Interface) {
            report(node.span, "conformance call targets " + name(node.symbol) +
                                  ", which is not a static requirement of an interface");
            return;
        }
        check_arity(node, 0);
        if (node.type_arguments.size() != 1) {
            report(node.span, "conformance call names " + std::to_string(node.type_arguments.size()) +
                                  " types; it goes through exactly one");
            return;
        }
        const auto& through = node.type_arguments.front();
        if (through.kind != TypeKind::TypeParameter) {
            report(node.span, "conformance call through " + describe(through) + " remains after specialization");
            return;
        }
        const auto interface = symbol(scope).owner;
        bool bounded = false;
        if (valid(through.symbol)) {
            const auto& parameter = symbol(through.symbol);
            std::vector<IrType> bounds;
            if (parameter.bound) bounds.push_back(*parameter.bound);
            bounds.insert(bounds.end(), parameter.additional_bounds.begin(), parameter.additional_bounds.end());
            for (const auto& bound : bounds) {
                for (const auto& view : nominal_views(program_, bound)) bounded = bounded || view.symbol == interface;
            }
        }
        if (!bounded)
            report(node.span, "conformance call through " + describe(through) + ", which no bound of " +
                                  name(interface) + " constrains");
    }

    void check_arity(const IrNode& node, std::size_t leading) {
        const auto parameters = valid(node.symbol) ? symbol(node.symbol).parameters.size() : 0;
        if (node.operands.size() != leading + parameters) {
            report(node.span, "call passes " + std::to_string(node.operands.size() - std::min(leading, node.operands.size())) +
                              " argument(s) to " + name(node.symbol) + ", which takes " +
                              std::to_string(parameters));
        }
    }

    bool check_constructor(const IrNode& node, std::string_view operation) {
        if (node.symbol == no_symbol) return true;
        if (!check_symbol_kind(node, {SymbolKind::Function}, operation)) return false;
        const auto& constructor = symbol(node.symbol);
        if (constructor.name != "init" || !constructor.has_body || constructor.external ||
            !constructor.generics.empty() || constructor.type.kind != TypeKind::Void ||
            !valid(constructor.owner) || symbol(constructor.owner).kind != SymbolKind::Class) {
            report(node.span, std::string(operation) + " must name a class constructor");
            return false;
        }
        return true;
    }

    void check_make_closure(const IrNode& node) {
        if (!node.text.empty() && node.text != bound_closure && node.text != generator_closure &&
            !explicitly_owned_closure(node)) {
            report(node.span, "unknown closure construction form");
        }
        if ((node.text == bound_closure || node.text == owned_bound) && node.operands.size() != 1) {
            report(node.span, "a bound method requires one captured receiver");
        }
        if (!is_function_value(node.type)) {
            report(node.span, "closure construction requires a function type");
            return;
        }
        if (!check_symbol_kind(node, {SymbolKind::Function}, "closure constructor")) return;
        const auto& constructor = symbol(node.symbol);
        if (constructor.name != "init" || !constructor.has_body || !valid(constructor.owner) ||
            symbol(constructor.owner).kind != SymbolKind::Class ||
            !symbol(constructor.owner).name.starts_with("$closure")) {
            report(node.span, "closure constructor must initialize a closure environment");
            return;
        }
        const auto& layout = symbol(constructor.owner);
        if (node.type_arguments.size() != layout.generics.size()) {
            report(node.span, "closure environment has the wrong number of type arguments");
            return;
        }
        const auto instantiate = [&](IrType type) {
            return module_substitute(program_, std::move(type), layout.generics, node.type_arguments);
        };
        check_arity(node, 0);
        for (std::size_t i = 0; i < std::min(node.operands.size(), constructor.parameters.size()); ++i) {
            if (valid(constructor.parameters[i])) {
                require_assignable(node.operands[i].type, instantiate(symbol(constructor.parameters[i]).type),
                                   node.operands[i].span, "captured value");
            }
        }
        const auto method = std::ranges::find_if(program_.symbols, [&](const IrSymbol& item) {
            return item.owner == constructor.owner && item.name == "$invoke" && item.kind == SymbolKind::Function;
        });
        const auto& signature = node.type.arguments;
        if (method == program_.symbols.end() || !method->has_body || method->parameters.size() + 1 != signature.size() ||
            instantiate(method->type) != signature.back()) {
            report(node.span, "closure body does not have its declared function type");
            return;
        }
        for (std::size_t i = 0; i < method->parameters.size(); ++i) {
            if (!valid(method->parameters[i]) || instantiate(symbol(method->parameters[i]).type) != signature[i]) {
                report(node.span, "closure parameter does not have its declared type");
            }
        }
    }

    void check_call_closure(const IrNode& node) {
        if (node.symbol != no_symbol || !node.type_arguments.empty() || node.operands.empty() ||
            !is_function_value(node.operands.front().type)) {
            report(node.span, "a function-value call needs a callable operand and no type arguments");
            return;
        }
        const auto& signature = node.operands.front().type.arguments;
        if (node.operands.size() != signature.size() || node.type != signature.back()) {
            report(node.span, "function-value call does not match its signature");
            return;
        }
        for (std::size_t i = 1; i < node.operands.size(); ++i) {
            require_assignable(node.operands[i].type, signature[i - 1], node.operands[i].span, "function argument");
        }
    }

    // A generic call supplies one type argument per type parameter, and each
    // satisfies its parameter's bound. Lowering checks bounds too, but a .nir
    // file reaches the backend without lowering.
    void check_type_arguments(const IrNode& node) {
        if (!valid(node.symbol)) {
            return;
        }
        if (module_intrinsic(program_, node.symbol, "inject") && !injection_target(program_, node.type_arguments))
            report(node.span, "Std.Modules.inject requires module<Base> for an .Injectable contract");
        const auto& generics = symbol(node.symbol).generics;
        if (node.type_arguments.size() != generics.size()) {
            report(node.span, "call passes " + std::to_string(node.type_arguments.size()) + " type argument(s) to " +
                              name(node.symbol) + ", which takes " + std::to_string(generics.size()));
            return;
        }
        for (std::size_t i = 0; i < generics.size(); ++i) {
            if (!valid(generics[i])) continue;
            const auto& parameter = symbol(generics[i]);
            const auto check = [&](const IrType& declared) {
                const auto bound = substitute_type(declared, generics, node.type_arguments);
                if ((bound.kind == TypeKind::Module && incomplete_modules_.contains(node.type_arguments[i].symbol)) ||
                    (!satisfies_bound(program_, node.type_arguments[i], bound) &&
                     !primitive_conforms(program_, node.type_arguments[i], bound))) {
                    report(node.span, "type argument " + describe(node.type_arguments[i]) + " does not satisfy the bound " +
                                      describe(bound) + " of " + name(generics[i]));
                }
            };
            if (parameter.bound) check(*parameter.bound);
            for (const auto& bound : parameter.additional_bounds) check(bound);
        }
    }

    static IrType substitute(IrType type, SymbolId parameter, const IrType& argument) {
        if (type.kind == TypeKind::TypeParameter && type.symbol == parameter) {
            return argument;
        }
        for (auto& nested : type.arguments) {
            nested = substitute(std::move(nested), parameter, argument);
        }
        return type;
    }

    void check_load(const IrNode& node, const Context& context) {
        if (!check_symbol_kind(node, {SymbolKind::Local, SymbolKind::Parameter, SymbolKind::Global}, "load")) {
            return;
        }
        const auto& target = symbol(node.symbol);
        if (target.kind != SymbolKind::Global && !node.operands.empty()) {
            report(node.span, "load of " + name(node.symbol) + " has a receiver");
        }
        if (node.operands.size() > 1) {
            report(node.span, "load has more than one receiver");
        }
        if (target.kind == SymbolKind::Global && !node.operands.empty())
            check_member_receiver(node, node.operands.front(), "global");
        if (target.kind == SymbolKind::Global && !node.operands.empty() &&
            node.operands.front().type.kind != TypeKind::Module &&
            node.operands.front().type.kind != TypeKind::ModuleHandle &&
            !module_parameter(program_, node.operands.front().type.symbol) &&
            (!valid(target.owner) || !is_static_scope(symbol(target.owner)) ||
             !class_reference(node.operands.front().type))) {
            report(node.span, "only a static field can have a class reference qualifier");
        }
        if (target.kind == SymbolKind::Local && (target.owner != context.owner || !visible(node.symbol))) {
            report(node.span, "load of local " + name(node.symbol) +
                              " is not preceded by its initialization in an enclosing scope");
        }
        if (target.kind == SymbolKind::Parameter && target.owner != context.function) {
            report(node.span, "load of parameter " + name(node.symbol) + " outside its function");
        }
        if (target.kind != SymbolKind::Global && node.type != target.type) {
            report(node.span, "load has type " + describe(node.type) + ", but " + name(node.symbol) +
                              " has type " + describe(target.type));
        }
    }

    void check_element_access(const IrNode& node, const IrNode& collection, const IrNode& index) {
        if (!is_collection(collection.type)) {
            report(node.span, "indexing requires an array or list, found " + describe(collection.type));
        }
        expect_type(index, TypeKind::Integer, "collection index");
    }

    void check_integer_literal(const IrNode& node) {
        expect_operands(node, 0, "integer literal");
        const auto value = parse_integer_literal(node.text);
        if (node.type.kind == TypeKind::Char) {
            // A character literal: its code point, a Unicode scalar value.
            if (!value || value->negative || value->magnitude > 0x10FFFF ||
                (value->magnitude >= 0xD800 && value->magnitude <= 0xDFFF))
                report(node.span, "character literal '" + node.text + "' is not a Unicode scalar value");
            return;
        }
        expect_type(node, TypeKind::Integer, "integer literal");
        if (!value) {
            report(node.span, "integer literal '" + node.text + "' is not a decimal integer");
            return;
        }
        const auto format = specified_integer_format(node.type);
        if (format && !representable(*value, *format)) {
            report(node.span, "integer literal " + node.text + " is outside the range of " + describe(node.type));
        }
    }

    void check_unary(const IrNode& node) {
        if (!expect_operands(node, 1, "unary operation")) {
            return;
        }
        const auto& operand = node.operands.front().type;
        if (node.text == "!") {
            if (operand.kind != TypeKind::Bool || node.type.kind != TypeKind::Bool) {
                report(node.span, "'!' requires and produces bool");
            }
        } else if (node.text == "-") {
            if ((operand.kind != TypeKind::Integer && operand.kind != TypeKind::Float) || node.type != operand) {
                report(node.span, "unary '-' requires a numeric operand of its result type");
            }
        } else if (node.text == "~") {
            if (operand.kind != TypeKind::Integer || node.type != operand) {
                report(node.span, "'~' requires an integer operand of its result type");
            }
        } else {
            report(node.span, "unknown unary operator '" + node.text + "'");
        }
    }

    void check_scoped_value(const IrNode& node, Context& context, bool allow_void) {
        expect_operands(node, 0, "scoped value");
        if (node.body.empty()) {
            report(node.span, "a scoped value needs a result expression");
            return;
        }
        scopes_.emplace_back();
        auto nested = context;
        nested.loops = 0;
        nested.scoped_value = true;
        const auto facts = enum_tags_.size();
        for (std::size_t i = 0; i + 1 < node.body.size(); ++i) {
            check_statement(node.body[i], nested);
            after_statement(node.body[i]);
        }
        check_expression(node.body.back(), nested, allow_void);
        enum_tags_.resize(facts);
        // A fixed-array cast is a saved array, a length guard and the
        // same saved value. The guard is ordinary executable IR.
        const auto& saved = node.body.back();
        const bool length_cast = node.type.kind == TypeKind::Array && !node.type.name.empty() &&
            saved.type.kind == TypeKind::Array && saved.type.arguments == node.type.arguments &&
            node.body.size() == 3 && node.body[0].op == IrOp::Initialize && saved.op == IrOp::Load &&
            saved.symbol == node.body[0].symbol && node.body[1].op == IrOp::Branch &&
            node.body[1].body.size() == 1 && node.body[1].body[0].op == IrOp::TrapMessage &&
            node.body[1].alternative.empty() && node.body[1].operands.size() == 1 && [&] {
                const auto& guard = node.body[1].operands.front();
                if (guard.op != IrOp::Binary || guard.text != "!=" || guard.operands.size() != 2) return false;
                const auto& length = guard.operands[0];
                const auto& size = guard.operands[1];
                return size.op == IrOp::Integer && size.text == node.type.name &&
                       length.op == IrOp::Length && length.operands.size() == 1 &&
                       length.operands.front().op == IrOp::Load && length.operands.front().symbol == saved.symbol;
            }();
        if (!length_cast) require_assignable(saved.type, node.type, node.span, "scoped value result");
        scopes_.pop_back();
    }

    void check_select_value(const IrNode& node, Context& context) {
        if (expect_operands(node, 1, "select value"))
            expect_type(node.operands.front(), TypeKind::Bool, "selection condition");
        const auto selected = node.operands.empty() ? std::nullopt : tag_fact(node.operands.front());
        for (const auto* region : {&node.body, &node.alternative}) {
            if (region->size() != 1) {
                report(node.span, "each selection arm needs one result expression");
                continue;
            }
            const bool fact = selected && region == &node.body;
            if (fact) any_tags_.push_back(*selected);
            const auto facts = enum_tags_.size();
            if (!node.operands.empty())
                if (const auto tag = enum_fact(node.operands.front(), region == &node.body)) enum_tags_.push_back(*tag);
            check_value(region->front(), context);
            enum_tags_.resize(facts);
            if (fact) any_tags_.pop_back();
            require_assignable(region->front().type, node.type, node.span, "selection arm");
        }
    }

    void check_text_operation(const IrNode& node) {
        const IrType integer{TypeKind::Integer, "int32", no_symbol, {}};
        const IrType byte{TypeKind::Integer, "uint8", no_symbol, {}};
        const IrType boolean{TypeKind::Bool, "bool", no_symbol, {}};
        const IrType text{TypeKind::String, "string", no_symbol, {}};
        if (node.op == IrOp::TextFromUtf8) {
            if (expect_operands(node, 1, "string.from_utf8")) {
                const auto& source = node.operands.front().type;
                if (!is_collection(source) || source.arguments.front() != byte) {
                    report(node.span, "string.from_utf8 requires an array or list of bytes");
                }
            }
            if (node.type != IrType{TypeKind::Tuple, {}, no_symbol, {boolean, text}}) {
                report(node.span, "string.from_utf8 must return [bool, string]");
            }
            return;
        }
        const std::size_t arity = node.op == IrOp::TextLength ? 1 : node.op == IrOp::TextSlice ? 3 : 2;
        if (expect_operands(node, arity, "text operation")) {
            require_assignable(node.operands.front().type, text, node.span, "text receiver");
            const auto& argument_type = node.op == IrOp::TextEqual ? text : integer;
            for (std::size_t i = 1; i < arity; ++i)
                require_assignable(node.operands[i].type, argument_type, node.operands[i].span, "text argument");
        }
        const auto& result_type = node.op == IrOp::TextLength ? integer : node.op == IrOp::TextByteAt ? byte
                                : node.op == IrOp::TextSlice ? text : boolean;
        if (node.type != result_type) report(node.span, "text operation has an invalid result type");
        if (node.op == IrOp::TextEqual && node.text != "==" && node.text != "!=") {
            report(node.span, "text comparison requires == or !=");
        }
    }

    void check_enum_construct(const IrNode& node) {
        if (!check_symbol_kind(node, {SymbolKind::Variant}, "enum construction")) return;
        const auto& variant = symbol(node.symbol);
        if (node.type.kind != TypeKind::Enum || node.type.symbol != variant.owner ||
            !has_enum_payload(program_, variant.owner))
            report(node.span, "enum construction result must be its variant's enum with payloads");
        if (!expect_operands(node, variant.payload_types.size(), "enum construction")) return;
        const auto order = enum_field_order(node.text, variant.payload_types.size());
        if (!order) {
            report(node.span, "enum construction has an invalid payload field order");
            return;
        }
        for (std::size_t i = 0; i < node.operands.size(); ++i)
            require_assignable(node.operands[i].type, enum_payload_type(node.type, variant.payload_types[(*order)[i]]),
                               node.operands[i].span, "enum payload");
    }

    IrType enum_payload_type(const IrType& type, IrType field) const {
        if (type.kind == TypeKind::Enum && valid(type.symbol)) {
            const auto& generics = symbol(type.symbol).generics;
            for (std::size_t i = 0; i < std::min(generics.size(), type.arguments.size()); ++i)
                field = substitute(std::move(field), generics[i], type.arguments[i]);
        }
        return field;
    }

    void check_projection(const IrNode& node) {
        if (!expect_operands(node, 1, "projection")) return;
        const auto& source = node.operands.front().type;
        if (node.op == IrOp::Project && source.kind == TypeKind::Table) {
            const auto index = aggregate_index(node.text);
            if (!index || source.arguments.size() != 2 || *index >= table_size(program_, source.arguments.front()) ||
                node.type != source.arguments.back())
                report(node.span, "projection index or result type does not match the table");
            return;
        }
        const auto parts = aggregate_parts(program_, source);
        const auto* fields = &parts;
        if (node.op == IrOp::Project) {
            const bool record = source.kind == TypeKind::Record && program_.records_erased;
            if (source.kind != TypeKind::Tuple && !record) {
                report(node.span, "tuple projection requires a tuple");
                return;
            }
        } else {
            if (!check_symbol_kind(node, {SymbolKind::Variant}, "enum projection")) return;
            const auto& variant = symbol(node.symbol);
            if (source.kind != TypeKind::Enum || source.symbol != variant.owner) {
                report(node.span, "enum projection requires a value of the variant's enum type");
                return;
            }
            fields = &variant.payload_types;
            // A projection of a variant reads the words of that variant: it
            // is selected by a test that the value's tag is the variant's,
            // as an AnyUnpack is by a test of its any's tag.
            if (guarded_enum(variant.owner)) {
                const auto& base = node.operands.front();
                const auto ordinal = ordinal_of(node.symbol);
                if (!stable_local(base) ||
                    std::ranges::find(enum_tags_, std::pair{copied(base.symbol), ordinal}) == enum_tags_.end())
                    report(node.span, "enum projection of " + name(node.symbol) +
                                      " is not inside a region selected by a test that its tag is " +
                                      std::to_string(ordinal));
            }
        }
        const auto index = aggregate_index(node.text);
        if (!index || *index >= fields->size() ||
            node.type != (node.op == IrOp::Project ? (*fields)[*index] : enum_payload_type(source, (*fields)[*index])))
            report(node.span, "projection index or result type does not match the aggregate field");
    }

    void check_binary(const IrNode& node) {
        if (!expect_operands(node, 2, "binary operation")) {
            return;
        }
        const auto& left = node.operands[0].type;
        const auto& right = node.operands[1].type;
        const auto& op = node.text;
        if ((op == "==" || op == "!=") && class_reference(left) && class_reference(right)) {
            expect_type(node, TypeKind::Bool, "class comparison");
            return;
        }
        if (is_shift(op)) {
            if (left.kind != TypeKind::Integer || right.kind != TypeKind::Integer || node.type != left) {
                report(node.span, "a shift takes two integers and produces the left operand's type");
            }
            return;
        }
        if (left != right) {
            report(node.span, "binary operands have different types " + describe(left) + " and " +
                              describe(right));
            return;
        }
        const bool numeric = left.kind == TypeKind::Integer || left.kind == TypeKind::Float;
        if (op == "+" || op == "-" || op == "*" || op == "/" || op == "%" || is_bitwise_binary(op)) {
            if (((op == "%" || is_bitwise_binary(op)) && left.kind != TypeKind::Integer) ||
                (!numeric && !(op == "+" && left.kind == TypeKind::String))) {
                report(node.span, "operator '" + op + "' is not defined for " + describe(left));
            } else if (node.type != left) {
                report(node.span, "operator '" + op + "' produces " + describe(node.type) +
                                  " from operands of type " + describe(left));
            }
        } else if (op == "<" || op == "<=" || op == ">" || op == ">=" || op == "==" || op == "!=") {
            const bool equality = op == "==" || op == "!=";
            const bool scalar_enum = left.kind == TypeKind::Enum && !has_enum_payload(program_, left.symbol);
            if (!numeric && left.kind != TypeKind::Char && !(equality && (left.kind == TypeKind::Bool || scalar_enum))) {
                report(node.span, "operator '" + op + "' is not defined for " + describe(left));
            }
            expect_type(node, TypeKind::Bool, "comparison");
        } else {
            report(node.span, "unknown binary operator '" + op + "'");
        }
    }

    void check_short_circuit(const IrNode& node, Context& context) {
        if (node.text != "&&" && node.text != "||") {
            report(node.span, "unknown short-circuit operator '" + node.text + "'");
        }
        expect_type(node, TypeKind::Bool, "short-circuit result");
        if (expect_operands(node, 1, "short-circuit operation")) {
            expect_type(node.operands.front(), TypeKind::Bool, "short-circuit left operand");
        }
        if (node.body.size() != 1) {
            report(node.span, "short-circuit operation needs exactly one lazily evaluated operand");
            return;
        }
        check_value(node.body.front(), context);
        expect_type(node.body.front(), TypeKind::Bool, "short-circuit right operand");
    }

    void check_comparison_chain(const IrNode& node, Context& context) {
        expect_type(node, TypeKind::Bool, "comparison chain result");
        expect_operands(node, 0, "comparison chain");
        if (node.body.size() != 2 || node.body.front().op != IrOp::Initialize ||
            is_deferred_initialize(node.body.front()) ||
            !check_symbol_kind(node.body.front(), {SymbolKind::Local}, "comparison chain subject")) {
            report(node.span, "a comparison chain requires a subject binding followed by a boolean expression");
            return;
        }
        if (!symbol(node.body.front().symbol).constant) {
            report(node.span, "a comparison chain subject must be constant");
        }
        scopes_.emplace_back();
        check_initialize(node.body.front(), context);
        check_value(node.body.back(), context);
        expect_type(node.body.back(), TypeKind::Bool, "comparison chain body");
        scopes_.pop_back();
    }
};

} // namespace

std::vector<VerificationIssue> verify_ir(const IrProgram& program) {
    return Verifier(program).run();
}

bool endpoint_budget_wrapper(const IrProgram& program, const IrBody& body) {
    if (body.owner >= program.symbols.size() || body.instructions.size() != 1) return false;
    const auto& function = program.symbols[body.owner];
    const auto& scope = body.instructions.front();
    if (function.kind != SymbolKind::Function || !has_tag(function, TagId::Endpoint) ||
        scope.op != IrOp::TaskScope || scope.operands.size() != 1 || scope.symbol != no_symbol)
        return false;
    const auto& budget = scope.operands.front();
    if (budget.op != IrOp::Integer || budget.type != IrType{TypeKind::Integer, "uint64", no_symbol, {}}) return false;
    const auto value = optimization::integer_constant(budget);
    if (!value || value->format.is_signed) return false;
    try {
        const auto steps = call_step_limit(program, body.owner);
        return steps != 0 && value->unsigned_value == steps;
    } catch (const Diagnostic&) {
        return false;
    }
}

namespace {

// The trusted files of started host requests (Concurrency.md section 6.1).
bool started_request_file(const IrProgram& program, SymbolId id) {
    const auto file = source_file(program, id);
    if (file == no_symbol || file >= program.symbols.size()) return false;
    const auto& path = program.symbols[file].library_path;
    return path == "std/concurrent/internal/started.nra" || path == "std/concurrent/pending.nra";
}

void each_ir_node(const std::vector<IrNode>& nodes, const std::function<void(const IrNode&)>& visit) {
    for (const auto& node : nodes) {
        visit(node);
        each_ir_node(node.operands, visit);
        each_ir_node(node.body, visit);
        each_ir_node(node.alternative, visit);
    }
}

} // namespace

std::vector<VerificationIssue> verify_started_requests(const IrProgram& program) {
    std::vector<VerificationIssue> issues;
    // A select_handle() call of the library class `name` declared in `path`.
    const auto handle_call = [&](const IrNode& node, std::string_view name, std::string_view path) {
        if ((node.op != IrOp::Call && node.op != IrOp::VirtualCall) || node.symbol >= program.symbols.size())
            return false;
        const auto& target = program.symbols[node.symbol];
        if (target.name != "select_handle" || target.owner >= program.symbols.size()) return false;
        const auto& owner = program.symbols[target.owner];
        if (owner.kind != SymbolKind::Class || !owner.name.starts_with(name)) return false;
        const auto file = source_file(program, target.owner);
        return file != no_symbol && file < program.symbols.size() && program.symbols[file].library_path == path;
    };
    for (const auto& body : program.bodies) {
        const bool trusted = started_request_file(program, body.owner);
        // Locals that only an Initialize defines and only Loads read: a
        // request arm's handle may be one, initialized by Pending.select_handle().
        std::map<SymbolId, const IrNode*> defined;
        std::map<SymbolId, int> definitions;
        std::set<SymbolId> other_uses;
        each_ir_node(body.instructions, [&](const IrNode& node) {
            if (node.op == IrOp::Initialize && !node.operands.empty()) {
                defined[node.symbol] = &node.operands.front();
                ++definitions[node.symbol];
            } else if (node.op != IrOp::Load && node.op != IrOp::Initialize && node.symbol != no_symbol) {
                other_uses.insert(node.symbol);
            }
        });
        each_ir_node(body.instructions, [&](const IrNode& node) {
            if (node.op != IrOp::SchedulerCall) return;
            if (!trusted && node.text.starts_with("request.")) {
                issues.push_back({node.span, "scheduler operation '" + node.text +
                                                 "' is used outside the library files of started requests"});
                return;
            }
            if (node.text != "select" && node.text != "select+default") return;
            for (std::size_t at = 0; at + 1 < node.operands.size();) {
                const auto& kind = node.operands[at];
                // verify_ir refuses such an arm as well; this pass reports it
                // itself, so that it never stops checking on its own reading.
                if (kind.op != IrOp::Integer) {
                    issues.push_back({kind.span, "a select arm begins with its kind, a uint32 literal"});
                    break;
                }
                if (kind.text == "3" || kind.text == "4") {
                    const bool request = kind.text == "4";
                    const auto name = request ? std::string_view("Pending") : std::string_view("Timer");
                    const auto path = request ? std::string_view("std/concurrent/pending.nra")
                                              : std::string_view("std/concurrent/timer.nra");
                    const auto& handle = node.operands[at + 1];
                    bool trusted_handle = handle_call(handle, name, path);
                    if (!trusted_handle && handle.op == IrOp::Load && definitions[handle.symbol] == 1 &&
                        !other_uses.contains(handle.symbol))
                        trusted_handle = handle_call(*defined[handle.symbol], name, path);
                    if (!trusted_handle)
                        issues.push_back({handle.span, request ? "a request select arm waits on the select_handle() "
                                                                 "of a Std.Concurrent.Pending"
                                                               : "a timer select arm waits on the select_handle() of "
                                                                 "a Std.Concurrent.Timer"});
                }
                at += kind.text == "1" ? 3 : 2;
            }
        });
    }
    return issues;
}

namespace {

void throw_first(std::vector<VerificationIssue> issues, std::string_view stage) {
    if (!issues.empty()) {
        auto& first = issues.front();
        auto message = "NeuraIR verification failed " + std::string(stage) + ": " + first.message;
        if (issues.size() > 1) {
            message += " (and " + std::to_string(issues.size() - 1) + " more issue(s))";
        }
        throw Diagnostic(std::move(first.span), std::move(message)).with_code("E0899");
    }
}

} // namespace

void require_valid_ir(const IrProgram& program, std::string_view stage) { throw_first(verify_ir(program), stage); }

void require_valid_ir(const IrProgram& program, std::string_view stage, const std::set<SymbolId>& aside) {
    throw_first(Verifier(program, aside).run(), stage);
}

namespace {

// A class or interface type is never absent in lowered NeuraIR (Types.md,
// Optional types): `nil` of such a type is only an operand of an identity
// comparison, `===` or `!==`. Anywhere else it would put nil into a slot
// that the program and the image's OPTN metadata take to be never nil.
// The unwrap reason of a one-word optional exists only after specialization.
void require_never_absent_nil(const IrProgram& program, std::string_view stage) {
    const std::function<void(const IrNode&, const IrNode*)> visit = [&](const IrNode& node, const IrNode* parent) {
        if (node.op == IrOp::Nil && nil_type(program, node.type) &&
            !(parent && parent->op == IrOp::Binary &&
              (parent->text == "===" || parent->text == "!==" || parent->text == "==" || parent->text == "!=")))
            throw Diagnostic(node.span, "invalid NeuraIR " + std::string(stage) + ": nil of the class type " +
                                            node.type.name + ", which is never absent")
                .with_code("E0706");
        if (node.op == IrOp::Fail && node.text == "absent-reference")
            throw Diagnostic(node.span, "invalid NeuraIR " + std::string(stage) +
                                            ": the unwrap of a one-word optional before specialization")
                .with_code("E0706");
        for (const auto& child : node.operands) visit(child, &node);
        for (const auto& child : node.body) visit(child, &node);
        for (const auto& child : node.alternative) visit(child, &node);
    };
    for (const auto& body : program.bodies)
        for (const auto& node : body.instructions) visit(node, nullptr);
    for (const auto& constant : program.static_constants) visit(constant.value, nullptr);
}

} // namespace

void require_valid_lowered_ir(const IrProgram& program, std::string_view stage) {
    auto issues = verify_ir(program);
    if (issues.empty()) issues = verify_started_requests(program);
    if (issues.empty()) issues = verify_library_visibility(program);
    throw_first(std::move(issues), stage);
    require_never_absent_nil(program, stage);
}

} // namespace neura
