#pragma once

#include "neura-ir/ir.hpp"

#include <set>
#include <vector>

namespace neura::optimization {

// The owners of the bodies that a program started at `entries` can run, a
// superset of those IRtoNeuronConversion emits: initializers of files and
// modules, host callbacks, and from there every function a body calls, every
// target a dispatched call can have in the whole program, and the
// constructors, field initializers, `deinit` and `$invoke` of every class a
// reached body names. The set holds every function whose summary the
// analyses read for one of its bodies, so a reached body is optimized the
// same with or without the others.
std::set<SymbolId> reachable_bodies(const IrProgram& program, const std::vector<SymbolId>& entries);

} // namespace neura::optimization
