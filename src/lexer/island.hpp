#pragma once

#include <utility>

#include "lexer.hpp"

#include <optional>

namespace neura::island {

struct Start {
    TokenKind kind;
    std::size_t declaration;
};

// The opening brace is the next byte to be lexed.
std::optional<Start> start(const std::vector<Token>& tokens);
// Offset of the closing brace, when the body contains one.
std::optional<std::size_t> close(std::string_view source, std::size_t body, TokenKind kind);
// For a SQL island body that close() could not end: the offset and a short
// description of the quote, comment or {hole} that is still open, if any.
std::optional<std::pair<std::size_t, std::string>> unclosed_sql(std::string_view source, std::size_t body);
std::optional<std::size_t> close_neura(std::string_view source, std::size_t open, char close);
// Returns offset unchanged if no quoted SQL token or comment starts there,
// or npos for an unterminated token. The migration checker uses the same rules.
std::size_t skip_sql(std::string_view source, std::size_t offset);
// Move past an identifier or number when looking for Neura delimiters.
// Returns the original offset for any other token. The lexer validates numbers.
std::size_t skip_neura_word(std::string_view source, std::size_t offset);
// End of a template match pattern, outside literals and nested groups.
std::optional<std::size_t> match_arrow(std::string_view source, std::size_t begin);
bool html_void_element(std::string_view name);
// Offset where an unfinished island ends in editor mode.
std::size_t recover(std::string_view source, std::size_t open, std::size_t declaration);

} // namespace neura::island
