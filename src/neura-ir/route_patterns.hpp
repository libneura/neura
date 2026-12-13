#pragma once

#include "integer.hpp"
#include "ir.hpp"

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace neura::route_patterns {

struct Field {
    std::string name;
    IrType type;
    bool optional;
};

struct Segment {
    std::string text;
    std::size_t field = no_symbol;
};

struct Pattern {
    Span at;
    std::string variant;
    std::vector<Field> fields;
    std::vector<Segment> path;
    std::vector<std::size_t> query;
};

inline Diagnostic invalid(const Span& at, const std::string& why) {
    return Diagnostic(at, "invalid page route: " + why).with_code("E1051");
}

// Browser locations serialize non-ASCII path text as UTF-8 escapes. Keep
// URI path delimiters literal and escape other bytes before comparing
// patterns, so the checked representation is also the browser's spelling.
inline std::string literal_segment(std::string_view part) {
    constexpr std::string_view allowed = "-._~!$&'()+,;=:@";
    constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    for (const unsigned char c : part) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            allowed.find(static_cast<char>(c)) != std::string_view::npos) {
            result += static_cast<char>(c);
        } else {
            result += '%';
            result += hex[c >> 4];
            result += hex[c & 15];
        }
    }
    return result;
}

inline void check(Pattern& pattern, const std::string& source) {
    const auto& at = pattern.at;
    if (!source.starts_with('/')) throw invalid(at, "a path must be absolute");
    std::set<std::string> used;
    const auto bind = [&](const std::string& hole, bool query) {
        if (hole.size() < 3 || !hole.starts_with('{') || !hole.ends_with('}'))
            throw invalid(at, "a hole is written '{name}'");
        const auto name = hole.substr(1, hole.size() - 2);
        const auto field = std::ranges::find(pattern.fields, name, &Field::name);
        if (field == pattern.fields.end())
            throw invalid(at, "'" + name + "' is not a field of " + pattern.variant);
        if (!used.insert(name).second) throw invalid(at, "duplicate hole '" + name + "'");
        if (field->optional != query)
            throw invalid(at, "'" + name + "' must be a " + (query ? "path hole" : "query parameter"));
        return static_cast<std::size_t>(field - pattern.fields.begin());
    };
    const auto question = source.find('?');
    const auto path = source.substr(0, question);
    if (path != "/") {
        for (std::size_t start = 1;;) {
            const auto end = path.find('/', start);
            const auto part = path.substr(start, end - start);
            if (part.empty()) throw invalid(at, "a path segment is empty");
            if (part.starts_with('{')) {
                pattern.path.push_back({part, bind(part, false)});
            } else {
                if (part == "." || part == ".." || std::ranges::any_of(part, [](unsigned char ch) {
                    return ch <= 32 || ch == 127 || ch == '{' || ch == '}' || ch == '*' ||
                           ch == '#' || ch == '%' || ch == '\\';
                })) throw invalid(at, "invalid literal segment '" + part + "'");
                pattern.path.push_back({literal_segment(part)});
            }
            if (end == std::string::npos) break;
            start = end + 1;
        }
    }
    if (question != std::string::npos) {
        for (std::size_t start = question + 1;;) {
            const auto end = source.find('&', start);
            const auto pair = source.substr(start, end - start);
            const auto equals = pair.find('=');
            if (equals == std::string::npos || pair.substr(equals + 1) != "{" + pair.substr(0, equals) + "}")
                throw invalid(at, "a query parameter is written 'name={name}'");
            pattern.query.push_back(bind(pair.substr(equals + 1), true));
            if (end == std::string::npos) break;
            start = end + 1;
        }
    }
    for (const auto& field : pattern.fields)
        if (!used.contains(field.name)) throw invalid(at, "missing field '" + field.name + "'");
}

inline bool accepts_literal(const IrType& type, const std::string& text) {
    if (type.kind == TypeKind::String) {
        // Every '%' came from literal_segment above. It encodes a byte
        // that the string field encoder also escapes.
        if (text == "!" || text == "!." || text == "!..") return true;
        return std::ranges::all_of(text, [](unsigned char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~' || c == '%';
        });
    }
    if (type.kind == TypeKind::Bool) return text == "true" || text == "false";
    const auto value = parse_integer_literal(text);
    const auto format = specified_integer_format(type);
    return value && format && representable(*value, *format) &&
           text == (value->negative ? "-" : "") + std::to_string(value->magnitude);
}

// A query may be absent entirely. A pair of paths intersects iff all
// corresponding segments intersect. Integers of every width share zero,
// and only Booleans and integers have disjoint sets of hole values.
inline bool overlap(const Pattern& a, const Pattern& b) {
    if (a.path.size() != b.path.size()) return false;
    for (std::size_t i = 0; i < a.path.size(); ++i) {
        const auto& x = a.path[i];
        const auto& y = b.path[i];
        if (x.field == no_symbol && y.field == no_symbol) {
            if (x.text != y.text) return false;
        } else if (x.field == no_symbol) {
            if (!accepts_literal(b.fields[y.field].type, x.text)) return false;
        } else if (y.field == no_symbol) {
            if (!accepts_literal(a.fields[x.field].type, y.text)) return false;
        } else {
            const auto left = a.fields[x.field].type.kind;
            const auto right = b.fields[y.field].type.kind;
            if (left != right && left != TypeKind::String && right != TypeKind::String) return false;
        }
    }
    return true;
}

} // namespace neura::route_patterns
