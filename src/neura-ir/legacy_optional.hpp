#pragma once

#include "ir.hpp"

#include <vector>

namespace neura {

// NeuraIR before 1.21 (docs/NirFormat.md, Revision 1.21): a class,
// interface or `class` type there could hold nil, which from 1.21 on only
// its optional `C?` can. A reader of such an artifact reads each of those
// types, in a value's place, as the optional: a parameter, a result, a field,
// a local, a global, an element, a payload and a type argument. The type of
// a class itself, its base, the receiver and an allocation stay what they
// are. The bodies become what lowering writes for the optional: `nil` is
// None, a value that is never absent is lifted where an optional is
// expected, a member read, a call through it, `destroy` and an argument of a
// slot that is never absent unwrap it and trap when it is absent, as a nil
// reference trapped, `is` on an absent value is false, `as` keeps it absent,
// and a comparison with nil or between references tests presence first.
//
// `lifted` holds the symbols that a source file of the artifact declares,
// not its embedded library declarations, which link against the installed
// ones; `optional` is the library's Optional enum, linked into `program`.
// A construct it cannot read faithfully, such as an `any`, is refused with a
// NirError that names it, before anything reaches the program.
void lift_nullable_references(IrProgram& program, const std::vector<bool>& lifted, SymbolId optional);

// Whether a symbol in `lifted`, or a body it owns, names a type that
// lift_nullable_references reads as optional.
bool names_nullable_references(const IrProgram& program, const std::vector<bool>& lifted);

} // namespace neura
