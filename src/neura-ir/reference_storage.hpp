#pragma once

#include <string>

#include "ir.hpp"

namespace neura {

bool is_primitive_reference(const IrType& type);

// A new borrow box for `referent`, built as lowering builds one: the class
// `$reference` with its `$value` and two constructors. Specialization makes
// one for a type argument that no code borrowed by name, and reference
// materialization for the record that holds a borrowed component.
IrType make_reference_box(IrProgram& program, const IrType& referent, const std::string& written);

// The direct-field access still checks its retained Cell handle. It does
// not borrow through the primitive reference's original owner.
inline constexpr std::string_view retained_cell_field = "$retained_cell_field";

// Materialize checked addresses as reference-box operations. Local and
// parameter boxes carry a region placement marker, and globals use static
// storage. The whole linked program shares each primitive's box layout.
void materialize_reference_storage(IrProgram& program);

enum class ReferencePreparation { None, Parameter, Field, GlobalBox, GlobalValue };

// A boxed parameter is prepared before its function body. Addressable
// fields get their boxes before construction, and globals before startup.
ReferencePreparation reference_preparation(const IrNode& node);

} // namespace neura
