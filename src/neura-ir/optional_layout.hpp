#pragma once

#include "ir.hpp"

#include <optional>

namespace neura {

// The one-word optional (docs/lang/Types.md, Optional types). Lowering and
// .nir keep every `T?` as the library's enum Optional<T>. After
// specialization, an instance Optional<C> whose payload C is a class, an
// interface or the umbrella `class` is represented by the reference itself,
// with nil for the absent value: every type that names the instance becomes
// C, None becomes nil, Some(x) becomes x, its payload is the operand, and
// its tag is read from a nil test. The instance is decided on its written
// payload, so Optional<Optional<C>> (C??) stays an enum, now over the
// one-word C?, and Some(nil) stays distinct from None. Running the pass a
// second time changes nothing.
void erase_reference_optionals(IrProgram& program);

// Whether Optional<T> of the payload `type` is made one word: a class, an
// interface or `class` reference, not a compiler-made class or a primitive
// reference's cell.
bool one_word_optional_payload(const IrProgram& program, const IrType& type);

// Whether `generic` is the library's Optional enum.
bool is_library_optional(const IrProgram& program, SymbolId generic);

// The payload written for `symbol` when it is an instance of the library
// Optional, before erasure: for C?? that is the instance C?, even after the
// pass has made its values one word.
std::optional<IrType> library_optional_payload(const IrProgram& program, SymbolId symbol);

} // namespace neura
