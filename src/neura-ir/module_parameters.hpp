#pragma once

#include "ir.hpp"

#include <algorithm>
#include <set>

namespace neura {

// An unbound associated type names the alias that declared it. A projection
// R.Item also records the module parameter (or immutable handle binding) R.
// Both are symbol references, so linking renumbers them along with the body.
inline bool module_parameter(const IrProgram& program, SymbolId id) {
    return id < program.symbols.size() && program.symbols[id].kind == SymbolKind::TypeParameter &&
           program.symbols[id].bound && program.symbols[id].bound->kind == TypeKind::Module;
}

inline bool module_alias(const IrProgram& program, const IrType& type) {
    return type.kind == TypeKind::TypeParameter && type.symbol < program.symbols.size() &&
           program.symbols[type.symbol].kind == SymbolKind::Alias;
}

inline bool family_projection(const IrProgram& program, const IrType& type) {
    return type.kind == TypeKind::TypeParameter && type.arguments.size() == 1 &&
           module_alias(program, type.arguments.front()) && type.symbol < program.symbols.size();
}

inline bool dependent_declaration(const IrProgram& program, const IrType& type) {
    if (module_alias(program, type) || family_projection(program, type)) return true;
    return std::ranges::any_of(type.arguments, [&](const IrType& part) {
        return dependent_declaration(program, part);
    });
}

inline bool handle_family(const IrProgram& program, const IrType& type) {
    if (family_projection(program, type) && program.symbols[type.symbol].type.kind == TypeKind::ModuleHandle)
        return true;
    return std::ranges::any_of(type.arguments, [&](const IrType& part) { return handle_family(program, part); });
}

inline IrType project_family(const IrProgram& program, SymbolId binding, const IrType& alias) {
    return {TypeKind::TypeParameter, program.symbols[binding].name + "." + alias.name, binding, {alias}};
}

inline bool module_derives(const IrProgram& program, SymbolId provider, SymbolId base) {
    for (auto remaining = program.symbols.size(); remaining && provider < program.symbols.size(); --remaining) {
        const auto& item = program.symbols[provider];
        if (item.kind != SymbolKind::Module) return false;
        if (provider == base) return true;
        provider = item.base;
    }
    return false;
}

// On linked IR the representation of an opaque alias is already its
// underlying type. Name lookup stops at the first module that binds the
// requirement. Source lowering, which still sees opacity, uses its own map.
inline SymbolId provider_alias(const IrProgram& program, SymbolId provider, const IrType& requirement) {
    if (!module_alias(program, requirement)) return no_symbol;
    const auto& name = program.symbols[requirement.symbol].name;
    for (auto remaining = program.symbols.size(); remaining && provider < program.symbols.size(); --remaining) {
        if (provider == program.symbols[requirement.symbol].owner) return requirement.symbol;
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& item = program.symbols[id];
            if (item.owner == provider && item.kind == SymbolKind::Alias && item.name == name) return id;
        }
        provider = program.symbols[provider].base;
    }
    return no_symbol;
}

inline IrType provider_type(const IrProgram& program, IrType type, SymbolId provider) {
    if (const auto alias = provider_alias(program, provider, type); alias != no_symbol)
        return program.symbols[alias].type;
    for (auto& part : type.arguments) part = provider_type(program, std::move(part), provider);
    return type;
}

// Instantiate a generic signature, including projections embedded in
// collections, tuples, optionals and further generic instances.
inline IrType module_substitute(const IrProgram& program, IrType type, const std::vector<SymbolId>& parameters,
                                const std::vector<IrType>& arguments) {
    if (type.kind == TypeKind::TypeParameter) {
        for (std::size_t i = 0; i < std::min(parameters.size(), arguments.size()); ++i) {
            if (type.symbol != parameters[i]) continue;
            if (!family_projection(program, type)) return arguments[i];
            if (module_parameter(program, arguments[i].symbol) ||
                (arguments[i].symbol < program.symbols.size() &&
                 program.symbols[arguments[i].symbol].type.kind == TypeKind::ModuleHandle))
                return project_family(program, arguments[i].symbol, type.arguments.front());
            return provider_type(program, type.arguments.front(), arguments[i].symbol);
        }
    }
    for (auto& part : type.arguments) part = module_substitute(program, std::move(part), parameters, arguments);
    return type;
}

} // namespace neura
