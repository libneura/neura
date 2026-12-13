#pragma once

#include <algorithm>
#include <array>
#include <string_view>

namespace neura {

// Words reserved by the language revision (docs/lang/CoreLanguage.md,
// Reserved words). They are not names, except as a member name; the lexer
// still gives them as identifiers, so that the statements that begin with
// them parse as they do and a name spelled so keeps its old meaning while
// lowering reports it (E0284).
//
// The list lives in a header of its own so that the C import stage, which
// avoids these words, takes it without the lexer's object file: the doctor
// links that stage alone (scripts/check-core-closure.py).
inline constexpr auto reserved_words = std::to_array<std::string_view>({
    "record", "last", "virtual", "extension", "defer", "using", "scope", "spawn", "select", "iterator",
    "comptime", "loop", "unless", "with", "mut", "sealed", "synchronized", "table",
});

// Whether the spelling is a word that the language reserves although the
// lexer gives it as an identifier: a name spelled so is E0284 except as a
// member name (docs/diagnostics/E0284.md).
constexpr bool reserved_name(std::string_view spelling) {
    return std::ranges::find(reserved_words, spelling) != reserved_words.end();
}

} // namespace neura
