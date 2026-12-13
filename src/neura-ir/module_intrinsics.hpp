#pragma once

#include "host_binding.hpp"
#include "tags.hpp"

namespace neura {

// Only the SDK's own declarations are intrinsics. A same-named function in
// an application is a normal function or module requirement.
inline bool module_intrinsic(const IrProgram& program, SymbolId id, std::string_view name) {
    if (id >= program.symbols.size()) return false;
    const auto& item = program.symbols[id];
    if (item.kind != SymbolKind::Function || item.name != name || item.owner >= program.symbols.size())
        return false;
    const auto& owner = program.symbols[item.owner];
    if (owner.kind != SymbolKind::Module || owner.name != "Modules") return false;
    const auto file = source_file(program, item.owner);
    return file != no_symbol && program.symbols[file].library_path == "std/modules.nra";
}

inline bool injection_target(const IrProgram& program, const std::vector<IrType>& arguments) {
    if (arguments.size() != 1 || arguments.front().kind != TypeKind::ModuleHandle) return false;
    const auto contract = arguments.front().symbol;
    return contract < program.symbols.size() && program.symbols[contract].kind == SymbolKind::Module &&
           has_tag(program.symbols[contract], TagId::Injectable);
}

} // namespace neura
