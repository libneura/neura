#pragma once

#include "ir.hpp"

#include <optional>
#include <set>
#include <string>

namespace neura {

// Call after validating symbol and law references. Omit spans, proof choices
// and symbol indices so a source contract and a linked one agree.
std::string module_contract_digest(const IrProgram& program, SymbolId module);

// The original contract and its exported operations declare the maximum
// grant. Intermediate providers may request a subset, never add a grant.
std::set<std::string> module_capabilities(const IrProgram& program, SymbolId provider, SymbolId contract);

// The interface tags of a requirement and its fulfilment must agree
// (docs/lang/ModuleInterfaces.md, Fulfilment): .NoDiscard, .ThreadSafe and
// .NotThreadSafe, which change what a caller may do with a call, are on
// both or on neither. .Pure has its own rule (E0917), and the other
// correctness tags (.Total, .NoTrap, .NoAlloc and the algebraic tags) pass
// from the requirement to its fulfilment, which is checked against them
// (Laws.md). The first tag that breaks this, with whether the requirement
// carries it; nothing when they agree.
struct TagMismatch {
    std::string tag;
    bool required;
};
std::optional<TagMismatch> fulfilment_tag_mismatch(const IrSymbol& requirement, const IrSymbol& fulfilment);

class PurityAnalysis;

// A parameterized module holds no state and no startup work, so that
// specialization never copies either (docs/lang/ModuleInterfaces.md, Module
// parameters). Its module-level statements may only initialize constant
// bindings of a deeply immutable type that holds no class instance, each
// computed by a constant expression: no call of a function that is not pure,
// no dispatch whose targets are unknown, no host, scheduler or closure call,
// no allocation and no read of a reassignable binding. The first statement
// that breaks the rule, with the reason; nothing when the module keeps it.
struct ModuleStateIssue {
    Span span;
    std::string reason;
};
std::optional<ModuleStateIssue> parameterized_module_state(const IrProgram& program, const PurityAnalysis& purity,
                                                           SymbolId module);

} // namespace neura
