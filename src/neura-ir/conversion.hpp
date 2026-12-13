#pragma once

// Std.Core.Convertible<T> (docs/lang/Types.md, Conversions) as the stages
// after lowering read it from the IR. A class conforms to one instance of
// the interface for each type it converts to, and its `convert` has an
// alternative for each one: lowering links every such alternative to the
// requirement it implements, or to the base class's alternative that it
// overrides (`overrides`). The alternatives of one class differ by result
// type alone, so a call of one is matched by its result type.

#include "host_binding.hpp"
#include "ir.hpp"

namespace neura {

// The interface Std.Core.Convertible<T> or one of its instances: the
// interface that the trusted library declares in its own module file.
inline bool convertible_interface(const IrProgram& program, SymbolId id) {
    if (id >= program.symbols.size() || program.symbols[id].kind != SymbolKind::Interface) return false;
    const auto file = source_file(program, id);
    return file != no_symbol && program.symbols[file].library_path == "std/core/convertible.nra";
}

// Whether the function `id` is Convertible's requirement or implements it
// for one of its instances: its `overrides` links lead to the requirement.
inline bool conversion_member(const IrProgram& program, SymbolId id) {
    for (std::size_t count = 0; id < program.symbols.size() && count <= program.symbols.size(); ++count) {
        const auto& item = program.symbols[id];
        if (item.kind != SymbolKind::Function) return false;
        if (convertible_interface(program, item.owner)) return true;
        id = item.overrides;
    }
    return false;
}

// Whether a type names a type parameter, so that it can still become any
// result type in a specialization.
inline bool open_type(const IrType& type) {
    if (type.kind == TypeKind::TypeParameter) return true;
    for (const auto& argument : type.arguments)
        if (open_type(argument)) return true;
    return false;
}

// Whether a conversion member that returns `result` can answer a call of
// Convertible's requirement whose type is `wanted`: the same type, or one
// that a specialization can still make the same.
inline bool conversion_answers(const IrType& result, const IrType& wanted) {
    return result == wanted || open_type(result) || open_type(wanted);
}

} // namespace neura
