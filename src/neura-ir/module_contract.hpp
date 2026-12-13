#pragma once

#include "ir.hpp"

#include <set>

namespace neura {

// Call after validating symbol and law references. Omit spans, proof choices
// and symbol indices so a source contract and a linked one agree.
std::string module_contract_digest(const IrProgram& program, SymbolId module);

// The original contract and its exported operations declare the maximum
// grant. Intermediate providers may request a subset, never add a grant.
std::set<std::string> module_capabilities(const IrProgram& program, SymbolId provider, SymbolId contract);

} // namespace neura
