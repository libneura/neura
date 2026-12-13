#pragma once

// Delimiter scanning shared by the SQL island lexer and the PostgreSQL
// migration reader. No compiler or database dependency.
#include <algorithm>
#include <string_view>

namespace neura::sql::lexical {

inline bool identifier_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || static_cast<unsigned char>(c) >= 128;
}

inline bool identifier_char(char c) {
    return identifier_start(c) || (c >= '0' && c <= '9');
}

// Skip a quoted token or comment. Return at for any other byte and npos
// for an unterminated token.
inline std::size_t skip_quoted(std::string_view source, std::size_t at, bool postgres = false,
                               bool backslash_strings = false) {
    if (at >= source.size()) return at;
    const auto tail = source.substr(at);
    if (tail.starts_with("--")) return std::min(source.size(), source.find_first_of("\r\n", at + 2));
    if (tail.starts_with("/*")) {
        std::size_t depth = 1;
        for (auto i = at + 2; i + 1 < source.size(); ++i) {
            if (source[i] == '/' && source[i + 1] == '*') {
                ++depth;
                ++i;
            } else if (source[i] == '*' && source[i + 1] == '/') {
                if (--depth == 0) return i + 2;
                ++i;
            }
        }
        return std::string_view::npos;
    }
    if (tail.starts_with('$') && tail.size() > 1 && (tail[1] == '$' || identifier_start(tail[1]))) {
        auto i = at + 1;
        while (i < source.size() && identifier_char(source[i])) ++i;
        if (i < source.size() && source[i] == '$') {
            const auto delimiter = source.substr(at, i + 1 - at);
            const auto end = source.find(delimiter, i + 1);
            return end == std::string_view::npos ? end : end + delimiter.size();
        }
    }
    const bool escaped = (tail.starts_with("E'") || tail.starts_with("e'")) &&
                         (at == 0 || !identifier_char(source[at - 1]));
    if (escaped) ++at;
    const char quote = source[at];
    if (postgres && quote == '`') return at;
    const bool escapes = escaped || (backslash_strings && quote == '\'');
    if (quote != '\'' && quote != '"' && quote != '`') return at;
    for (auto i = at + 1; i < source.size(); ++i) {
        if (escapes && source[i] == '\\') ++i;
        else if (source[i] == quote) {
            if (i + 1 == source.size() || source[i + 1] != quote) return i + 1;
            ++i;
        }
    }
    return std::string_view::npos;
}
} // namespace neura::sql::lexical
