#pragma once

#include "ir.hpp"

#include <functional>

namespace neura {

// R3 of definite initialization (ObjectLifecycle.md, Definite
// initialization): the constructor of a class that can be subclassed never
// lets code that a subclass can override run on `instance`. The check reads
// the lowered constructors of the classes this compilation declared, from
// body `first_body` on, and follows `instance` into each callee it is given
// to. It is default-deny: a callee is init-safe only when its body is known
// and calls no overridable method on what may be `instance`, and does not
// store, return, capture or hand it to a task, a function value, a host
// binding or an operation the check does not follow. A violation throws
// E0594 with the chain of calls from the constructor to the operation.
//
// `subclassable` says whether a class can have subclasses; `opaque` whether
// a function's body comes from an imported artifact and is not available.
void check_init_safety(const IrProgram& program, std::size_t first_body,
                       const std::function<bool(SymbolId)>& subclassable,
                       const std::function<bool(SymbolId)>& opaque);

} // namespace neura
