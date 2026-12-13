#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <string_view>

namespace neura {

// The words that may stand before a declaration's `let`, `const` or `last`
// (docs/lang/CoreLanguage.md, Modifiers), in their canonical order: the
// parser accepts them in any order and the formatter writes them in this
// one. `export`, `static` and `override` are keywords, `sealed`,
// `synchronized`, `extension` and `mut` are reserved words, and `proof` is a
// word only before an introducer; callers check the token's kind.
//
// The parser, island recovery, completion and the formatter read this one
// list. It is inline, with no object file, like reserved_words.hpp, so that
// a stage that takes it does not take the lexer with it
// (scripts/check-core-closure.py).
inline constexpr auto modifier_words = std::to_array<std::string_view>({
    "export", "static", "override", "sealed", "synchronized", "extension", "mut", "proof",
});

// The word's place in the canonical order, or modifier_words.size() when it
// is not a modifier word.
constexpr std::size_t modifier_rank(std::string_view word) {
    return static_cast<std::size_t>(std::ranges::find(modifier_words, word) - modifier_words.begin());
}

constexpr bool modifier_word(std::string_view word) { return modifier_rank(word) < modifier_words.size(); }

} // namespace neura
