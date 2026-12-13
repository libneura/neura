#pragma once

#include "ir.hpp"

namespace neura {

// A total table has the layout of a tuple, one V per key in discriminant
// order. Its name and key symbol distinguish it from an ordinary tuple of
// V and from a table over a different enum. A bool key has no symbol.
inline bool table_type(const IrType& type) {
    return type.kind == TypeKind::Tuple && type.name == "table";
}

} // namespace neura
