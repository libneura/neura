#pragma once

#include "ir.hpp"
#include "nominal.hpp"
#include "reference_storage.hpp"
#include "value_record.hpp"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace neura {

// The parts `==` compares (docs/lang/Types.md, Equality): an integer, a
// float, a Boolean, a string, a character, a class or interface reference
// (whose `==` calls `equals`) and a type parameter (compared as its argument
// is, which specialization checks), and the tuples, records and enums
// (optionals among them) made of them. The first part of `type`, at any
// depth of those, that is none of them, such as a list, an array, `any` or
// a function value, or nothing when `==` compares every part. The one rule
// for lowering (E0413 at the comparison), the verifier (a structural
// ValueEquals read from a .nir) and specialization (a type argument), so
// that they cannot drift apart. Whether a record or enum instance has such
// a part depends on its type arguments only through whether each has one,
// so the declaration with those answers is the key: a key met again on the
// way to itself adds nothing, which ends polymorphic recursion, as `R<T>`
// holding `R<(T, T)>?` (the search of InlineSearch in lowering_records.inc).
inline std::optional<IrType> uncompared_part(const IrProgram& program, const IrType& root) {
    struct Result {
        std::optional<IrType> found;
        bool assumed = false;
    };
    std::set<std::string> on_way;
    std::map<std::string, std::optional<IrType>> done;
    const auto leaf = [&](const IrType& type) -> std::optional<IrType> {
        switch (type.kind) {
        case TypeKind::Integer:
        case TypeKind::Float:
        case TypeKind::Bool:
        case TypeKind::String:
        case TypeKind::Char:
        case TypeKind::TypeParameter:
            return std::nullopt;
        case TypeKind::Object:
            // A class or interface reference; a function value is an object
            // of a `$signature` class, and `&T` a primitive reference.
            if (type.symbol < program.symbols.size() && !is_primitive_reference(type) &&
                !program.symbols[type.symbol].name.starts_with("$signature") &&
                (program.symbols[type.symbol].kind == SymbolKind::Class ||
                 program.symbols[type.symbol].kind == SymbolKind::Interface))
                return std::nullopt;
            return type;
        default:
            return type;
        }
    };
    const auto visit = [&](const auto& self, const IrType& type) -> Result {
        const auto parts = [&](const std::vector<IrType>& types) {
            Result result;
            for (const auto& part : types) {
                auto item = self(self, part);
                result.assumed = result.assumed || item.assumed;
                if (item.found) return Result{std::move(item.found), result.assumed};
            }
            return result;
        };
        if (type.kind == TypeKind::Tuple) return parts(type.arguments);
        if ((type.kind != TypeKind::Record && type.kind != TypeKind::Enum) || type.symbol >= program.symbols.size())
            return {leaf(type), false};
        bool assumed = false;
        auto key = std::to_string(type.symbol) + ":";
        for (const auto& argument : type.arguments) {
            const auto answer = self(self, argument);
            assumed = assumed || answer.assumed;
            key += answer.found ? '1' : '0';
        }
        if (const auto known = done.find(key); known != done.end()) return {known->second, assumed};
        if (!on_way.insert(key).second) return {std::nullopt, true};
        Result result;
        if (type.kind == TypeKind::Record) {
            result = parts(record_component_types(program, type));
        } else {
            const auto& generics = program.symbols[type.symbol].generics;
            std::vector<IrType> payloads;
            for (const auto& item : program.symbols)
                if (item.kind == SymbolKind::Variant && item.owner == type.symbol)
                    for (const auto& payload : item.payload_types)
                        payloads.push_back(substitute_type(payload, generics, type.arguments));
            result = parts(payloads);
        }
        on_way.erase(key);
        if (result.found || !result.assumed) done.emplace(key, result.found);
        result.assumed = result.assumed || assumed;
        return result;
    };
    return visit(visit, root).found;
}

// A part that uncompared_part found, named for a message: "a list", "an
// array", "'any'", "a function value", or "a value of type <name>".
inline std::string uncompared_part_name(const IrProgram& program, const IrType& part) {
    switch (part.kind) {
    case TypeKind::List: return "a list";
    case TypeKind::Array: return "an array";
    case TypeKind::Any: return "'any'";
    case TypeKind::Callable: return "a function value";
    case TypeKind::Object:
        if (part.symbol < program.symbols.size() && program.symbols[part.symbol].name.starts_with("$signature"))
            return "a function value";
        break;
    default:
        break;
    }
    return "a value of type " + (part.name.empty() ? std::string("?") : part.name);
}

} // namespace neura
