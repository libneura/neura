#pragma once

#include <algorithm>
#include <array>
#include <string_view>

namespace neura {

// The built-in type names (docs/lang/Types.md, Built-in type names). Each
// means its built-in type wherever a type is read, so no declaration that
// names a type takes one (E0311 for `any`, E0589 for the others). Lowering
// reads the types from these lists, and the C import stage renames a C name
// that is one of them. The list lives in a header of its own, as
// reserved_words.hpp does, so that the C import stage takes it without
// lowering's object files.
inline constexpr auto builtin_integer_types = std::to_array<std::string_view>({
    "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64",
});
inline constexpr auto builtin_float_types = std::to_array<std::string_view>({
    "float16", "float32", "float64", "bfloat16",
});
// The other names: `int`, `byte` and `float` are other names of int32, uint8
// and float32, `char` is one Unicode scalar value, and `List` is the
// built-in list, written `List<T>`.
inline constexpr auto builtin_other_types = std::to_array<std::string_view>({
    "type", "void", "bool", "string", "any", "char", "int", "byte", "float", "List",
});

constexpr bool builtin_type_name(std::string_view name) {
    return std::ranges::find(builtin_integer_types, name) != builtin_integer_types.end() ||
           std::ranges::find(builtin_float_types, name) != builtin_float_types.end() ||
           std::ranges::find(builtin_other_types, name) != builtin_other_types.end();
}

} // namespace neura
