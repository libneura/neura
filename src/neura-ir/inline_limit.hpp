#pragma once

#include "ir.hpp"
#include "value_layout.hpp"

#include <cstddef>
#include <map>
#include <string>

namespace neura {

// The limit on the value words of one inline value (docs/design/Storage030.md,
// "Inline tuples and payload enums"). It is also the largest aggregate element
// NVR 1.7 allows.
inline constexpr std::size_t max_inline_words = 64;

// The source spelling of a tuple shape for diagnostics, with a run of equal
// elements shortened to `T x N`, as in "[int32 x 65]".
std::string describe_shape(const IrProgram& program, const IrType& type);

// E0449 for a tuple or payload enum type of more than max_inline_words value
// words, at `span`.
Diagnostic inline_limit_diagnostic(const IrProgram& program, const IrType& type, const Span& span);
// The same, with `label` as the primary label.
Diagnostic inline_limit_diagnostic(const IrProgram& program, const IrType& type, const Span& span,
                                   const std::string& label);

// Checks every type the specialized program declares or computes: a symbol's
// type, a parameter, a field, a local, and every node of every body. Generic
// declarations are skipped, as for containment, and each instance is checked
// on its own. Throws E0449 at the first type over the limit.
void check_inline_limit(const IrProgram& program);

// The same check, right after specialization, with where each instance was
// instantiated: a symbol or body of an instance of a generic declaration
// (the instance itself, or any symbol it owns) is reported at the program's
// site that instantiated it, labelled "instantiated here", with the type's
// place in the generic code as a secondary label.
void check_inline_limit(const IrProgram& program, const std::map<SymbolId, Span>& instantiated_at);

} // namespace neura
