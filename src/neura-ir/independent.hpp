#pragma once
#include "ir.hpp"

namespace neura {

// Reprove concrete goals without consulting the elaborator or its caches.
void independent_verdict(const IrProgram& program, std::size_t fuel = default_proof_fuel);

// Extract the host's own statements and additive defaults before erasure.
std::string module_profiles(const IrProgram& program);
void prepare_module_contracts(IrProgram& program);

// Finite operation graphs checked against the actual circuit at admission.
std::string module_certificate(const IrProgram& program, SymbolId contract, SymbolId provider);

} // namespace neura
