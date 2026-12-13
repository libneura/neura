#pragma once

#include "ir.hpp"
#include "endpoints.hpp"

#include <map>
#include <span>
#include <string_view>

namespace neura {

// A closure class name that the linker preserves independently of symbol IDs.
inline constexpr std::string_view stable_closure_prefix = "$closure@";

struct LinkedImports {
    IrProgram program;
    ApplicationOptions application{};
    std::map<std::pair<std::string, std::string>, SymbolId> modules;
    // Available top-level module selectors for spelling a transitive schema
    // type in an ordinary-source expansion. Not serialized.
    std::map<SymbolId, std::string> artifact_origins;
};

// Merge a lowered compilation unit into a single symbol space. Files with
// identical identities must have compatible definitions after remapping.
// The result maps every symbol in incoming to its symbol in destination.
std::vector<SymbolId> link_ir(IrProgram& destination, IrProgram incoming, const Span& import_site,
                              std::size_t proof_fuel = default_proof_fuel);

// Older artifacts encode an extra overload branch's group in its name.
SymbolId legacy_overload_group(std::string_view name);

// Remove proof-only declarations and keep the order of executable symbols.
// Remap any entry points the caller selected before erasure.
void erase_laws(IrProgram& program, std::span<SymbolId> entries = {});

// Rewrite every executable reference after filtering declarations. A
// no_symbol in the dense mapping marks a declaration to discard.
void retain_symbols(IrProgram& program, const std::vector<SymbolId>& mapping);

} // namespace neura
