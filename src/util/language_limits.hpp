#pragma once

// The language's nesting limits (docs/lang/CoreLanguage.md, "Limits"). They
// are constants of the language, the same on every platform, so a program is
// accepted or rejected by its text alone. The compiler runs on a thread whose
// stack is sized for them, with a margin of four in a sanitized build too
// (cli/tool.hpp, compiler_stack_bytes).

#include <cstddef>

namespace neura::limits {

// The depth of the syntax tree, which the parser counts (E0809).
inline constexpr std::size_t syntax_nesting = 4096;

// The nesting of lowering's own work (E0810): the syntax of a declaration,
// together with the declarations that lowering resolves inside it because
// they are used before they are resolved.
inline constexpr std::size_t lowering_nesting = 6144;

// The nesting of NeuraIR in a .nir file (E0811), as its reader counts it:
// one level for each list of nodes and each type, law term, law proof and
// attribute value inside another. The writer refuses a program the reader
// would refuse, counting the same way (neura-ir/nir_format.cpp).
inline constexpr std::size_t nir_nesting = 1024;

} // namespace neura::limits
