#pragma once

#include "ir.hpp"

#include <set>

namespace neura {

// Make first active use explicit in the ordinary IR call and state
// operations. Linked IR already has guards and initialization regions.
// `absent_statics` are the statics of an optional type without an
// initializer: their absent value stays in the static scope, where the image
// holds it from load, so no read ever finds them pending.
void lower_static_initializers(IrProgram& program, const std::set<SymbolId>& singletons,
                               const std::set<SymbolId>& absent_statics = {},
                               std::size_t linked_symbols = 0, std::size_t linked_bodies = 0);

} // namespace neura
