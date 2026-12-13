#pragma once

// Primitive conformance to static contracts (docs/design/Records030.md,
// Primitive conformance and the contracts), shared by lowering's bound checks
// and the verifier's. A primitive conforms to an interface instance only
// through its companion module, whose functions carry static.implements for
// the primitive: it satisfies a bound when the bound's interface and its
// parents have static requirements only, and each requirement has an
// implementation for the primitive with the signature that the bound's type
// arguments give it.

#include "attributes.hpp"
#include "host_binding.hpp"
#include "nominal.hpp"

#include <map>
#include <optional>
#include <string_view>
#include <vector>

namespace neura {

// The companion module of each primitive, in the trusted standard library.
struct PrimitiveWrapper {
    std::string_view module;
    std::string_view path;
};

// The companion of each primitive, by the primitive's type name. Lowering
// finds a companion here (primitive_wrapper), and the linker accepts a
// `$primitive` dependency only on a module listed here.
inline constexpr std::pair<std::string_view, PrimitiveWrapper> primitive_wrappers[] = {
    {"bool", {"Bool", "std/core/bool.nra"}},
    {"string", {"String", "std/core/string.nra"}},
    {"int8", {"Int8", "std/core/int8.nra"}},
    {"int16", {"Int16", "std/core/int16.nra"}},
    {"int32", {"Int32", "std/core/int32.nra"}},
    {"int64", {"Int64", "std/core/int64.nra"}},
    {"uint8", {"UInt8", "std/core/u-int8.nra"}},
    {"uint16", {"UInt16", "std/core/u-int16.nra"}},
    {"uint32", {"UInt32", "std/core/u-int32.nra"}},
    {"uint64", {"UInt64", "std/core/u-int64.nra"}},
    {"float16", {"Float16", "std/core/float16.nra"}},
    {"bfloat16", {"BFloat16", "std/core/b-float16.nra"}},
    {"float32", {"Float32", "std/core/float32.nra"}},
    {"float64", {"Float64", "std/core/float64.nra"}},
    {"char", {"Character", "std/core/character.nra"}},
};

inline std::optional<PrimitiveWrapper> primitive_wrapper(const IrType& type) {
    if (type.kind != TypeKind::Bool && type.kind != TypeKind::String && type.kind != TypeKind::Char &&
        type.kind != TypeKind::Integer && type.kind != TypeKind::Float) return std::nullopt;
    const auto found =
        std::ranges::find_if(primitive_wrappers, [&](const auto& entry) { return entry.first == type.name; });
    return found == std::end(primitive_wrappers) ? std::nullopt : std::optional{found->second};
}

// The contracts of Std.Core.Arithmetic that a primitive's companion declares.
// Lowering reads this list for a companion that arrives without its
// declaration (an artifact: check_module_conformance), and the linker reads the
// same list to decide which static.implements facts an artifact may add to a
// library file, so the two cannot drift. It matches what the library files
// declare after `module implements`.
inline std::vector<std::string_view> companion_contract_names(const IrType& primitive) {
    if (primitive.kind == TypeKind::Integer) return {"Additive", "Multiplicative", "Ordered", "Parseable"};
    if (primitive.kind == TypeKind::Float) return {"Additive", "Multiplicative", "Parseable"};
    if (primitive.kind == TypeKind::Bool) return {"Ordered", "Parseable"};
    if (primitive.kind == TypeKind::Char) return {"Ordered"};
    return {};
}

// Whether `name` in the library file `path` is the companion of a primitive.
inline bool primitive_companion(std::string_view path, std::string_view name) {
    return std::ranges::any_of(primitive_wrappers, [&](const auto& entry) {
        return entry.second.path == path && entry.second.module == name;
    });
}

// Whether `module` is the companion of `primitive`: the module and the library
// file that primitive_wrapper names.
inline bool is_companion_of(const IrProgram& program, SymbolId module, const IrType& primitive) {
    const auto wrapper = primitive_wrapper(primitive);
    if (!wrapper || module >= program.symbols.size() || program.symbols[module].kind != SymbolKind::Module) return false;
    const auto file = source_file(program, module);
    return file != no_symbol && program.symbols[file].library_path == wrapper->path &&
           program.symbols[module].name == wrapper->module;
}

// Whether the companion of `primitive` declares a contract that is, or
// extends, `interface` (an interface of the program, by symbol): the
// requirements a companion implements are those of each contract it declares
// and of the interfaces they extend (nominal_views), as lowering reads them.
inline bool companion_declares(const IrProgram& program, const IrType& primitive, SymbolId interface) {
    for (const auto name : companion_contract_names(primitive)) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& contract = program.symbols[id];
            if (contract.kind != SymbolKind::Interface || contract.name != name) continue;
            const auto file = source_file(program, id);
            if (file == no_symbol || program.symbols[file].library_path != "std/core/arithmetic.nra") continue;
            for (const auto& view : nominal_views(program, contract.type)) {
                if (view.symbol == interface) return true;
            }
        }
    }
    return false;
}

inline bool primitive_type(const IrType& type) {
    return type.kind == TypeKind::Bool || type.kind == TypeKind::Integer || type.kind == TypeKind::Float ||
           type.kind == TypeKind::String || type.kind == TypeKind::Char;
}

inline bool primitive_conforms(const IrProgram& program, const IrType& primitive, const IrType& bound) {
    if (!primitive_type(primitive) || bound.kind != TypeKind::Object || bound.symbol >= program.symbols.size() ||
        program.symbols[bound.symbol].kind != SymbolKind::Interface)
        return false;
    // The implementations for the primitive, by requirement.
    std::map<SymbolId, SymbolId> implementations;
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        for (const auto* attribute : find_attributes(program.symbols[id], AttributeId::StaticImplements)) {
            const auto& items = attribute->value.items;
            if (items.size() == 2 && items[1].type == primitive) implementations.emplace(items[0].symbol, id);
        }
    }
    if (implementations.empty()) return false;
    for (const auto& view : nominal_views(program, bound)) {
        if (view.kind != TypeKind::Object || view.symbol >= program.symbols.size()) return false;
        const auto& interface = program.symbols[view.symbol];
        // The umbrella class every interface extends adds no requirement.
        if (interface.kind != SymbolKind::Interface) continue;
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& member = program.symbols[id];
            if (member.owner == no_symbol || member.owner >= program.symbols.size()) continue;
            const auto& scope = program.symbols[member.owner];
            const bool instance_member = member.owner == view.symbol && member.kind != SymbolKind::TypeParameter &&
                                         !is_static_scope(member);
            const bool requirement = member.kind == SymbolKind::Function && !member.has_body && !member.external &&
                                     is_static_scope(scope) && scope.owner == view.symbol;
            // A primitive conforms only to a static contract.
            if (instance_member) return false;
            if (!requirement) continue;
            const auto found = implementations.find(id);
            if (found == implementations.end()) return false;
            const auto& implementation = program.symbols[found->second];
            const auto expected = [&](const IrType& type) {
                return substitute_type(type, interface.generics, view.arguments);
            };
            if (implementation.type != expected(member.type) ||
                implementation.parameters.size() != member.parameters.size())
                return false;
            for (std::size_t i = 0; i < member.parameters.size(); ++i) {
                if (program.symbols[implementation.parameters[i]].type !=
                    expected(program.symbols[member.parameters[i]].type))
                    return false;
            }
        }
    }
    return true;
}

} // namespace neura
