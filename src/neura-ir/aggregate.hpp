#pragma once

#include "ir.hpp"

#include <algorithm>
#include <charconv>
#include <map>
#include <optional>
#include <set>
#include <string_view>

namespace neura {

inline bool has_enum_payload(const IrProgram& program, SymbolId enumeration) {
    return std::ranges::any_of(program.symbols, [enumeration](const IrSymbol& symbol) {
        return symbol.kind == SymbolKind::Variant && symbol.owner == enumeration && !symbol.payload_types.empty();
    });
}

// Value members recurse into active payloads. A recursive enum, held by
// value or behind a collection, revisits the same declaration with the same
// argument capabilities: a declaration being decided is assumed to support
// them, and every part must. Each declaration is decided once per question,
// as Tarjan's algorithm finds a strongly connected group: each declaration
// gets the next number of a counter that never goes back, so an answer that
// assumed a declaration names it by a number no other declaration reuses. A
// `false` is final and drops the answers given while deciding the
// declaration it decides; a `true` is final when it assumed no declaration
// numbered before it (it is the root of its group), and then makes final
// every answer given while deciding it.
inline bool supports_value_members(const IrProgram& program, const IrType& type) {
    using Bindings = std::map<SymbolId, bool>;
    using Node = std::pair<SymbolId, std::vector<bool>>;
    constexpr auto none = static_cast<std::size_t>(-1);
    // An answer, and the number of the earliest declaration still open that
    // it assumed (none if it assumed nothing).
    struct Answer {
        bool value;
        std::size_t low;
    };
    struct Provisional {
        std::size_t stamp;
        std::size_t low;
    };
    std::map<Node, bool> decided;
    std::map<Node, std::size_t> deciding;
    std::map<Node, Provisional> provisional;
    std::size_t clock = 0;
    std::size_t next_number = 0;
    const auto supports = [&](const auto& self, const IrType& item, const Bindings& bindings) -> Answer {
        switch (item.kind) {
        case TypeKind::Void:
        case TypeKind::ModuleHandle:
        case TypeKind::Module:
        case TypeKind::Callable:
        case TypeKind::Table:
        case TypeKind::Any:
            return {false, none};
        case TypeKind::TypeParameter: {
            const auto found = bindings.find(item.symbol);
            return {found == bindings.end() || found->second, none};
        }
        case TypeKind::Enum:
        case TypeKind::Record: {
            // A record's parts are its components (value_record.hpp), an
            // enum's its variants' payloads.
            if (item.symbol >= program.symbols.size()) return {false, none};
            const auto& parameters = program.symbols[item.symbol].generics;
            Bindings inner;
            std::vector<bool> capabilities;
            std::size_t low = none;
            for (std::size_t i = 0; i < parameters.size() && i < item.arguments.size(); ++i) {
                const auto available = self(self, item.arguments[i], bindings);
                low = std::min(low, available.low);
                inner.emplace(parameters[i], available.value);
                capabilities.push_back(available.value);
            }
            const Node node{item.symbol, std::move(capabilities)};
            if (const auto found = decided.find(node); found != decided.end()) return {found->second, low};
            if (const auto found = deciding.find(node); found != deciding.end())
                return {true, std::min(low, found->second)};
            if (const auto found = provisional.find(node); found != provisional.end())
                return {true, std::min(low, found->second.low)};
            const auto position = next_number++;
            const auto start = clock;
            deciding.emplace(node, position);
            std::size_t own = none;
            const auto part = [&](const IrType& payload) {
                const auto answer = self(self, payload, inner);
                if (!answer.value) return false;
                own = std::min(own, answer.low);
                return true;
            };
            bool all = true;
            for (const auto& member : program.symbols) {
                if (member.owner != item.symbol) continue;
                if (item.kind == TypeKind::Record && member.kind == SymbolKind::Field) all = part(member.type);
                if (item.kind == TypeKind::Enum && member.kind == SymbolKind::Variant)
                    for (const auto& payload : member.payload_types)
                        if (!(all = part(payload))) break;
                if (!all) break;
            }
            if (!all) {
                deciding.erase(node);
                decided[node] = false;
                std::erase_if(provisional, [&](const auto& entry) { return entry.second.stamp >= start; });
                return {false, none};
            }
            deciding.erase(node);
            if (own == none || own >= position) {
                decided[node] = true;
                std::erase_if(provisional, [&](const auto& entry) {
                    if (entry.second.stamp < start) return false;
                    decided[entry.first] = true;
                    return true;
                });
                return {true, low};
            }
            provisional[node] = {clock++, own};
            return {true, std::min(low, own)};
        }
        case TypeKind::Array:
        case TypeKind::List:
        case TypeKind::Tuple: {
            std::size_t low = none;
            for (const auto& part : item.arguments) {
                const auto answer = self(self, part, bindings);
                if (!answer.value) return {false, none};
                low = std::min(low, answer.low);
            }
            return {true, low};
        }
        default:
            return {true, none};
        }
    };
    return supports(supports, type, {}).value;
}

inline std::size_t enum_ordinal(const IrProgram& program, SymbolId variant) {
    const auto owner = program.symbols[variant].owner;
    std::size_t ordinal = 0;
    for (SymbolId id = 0; id < variant; ++id) {
        const auto& symbol = program.symbols[id];
        if (symbol.kind == SymbolKind::Variant && symbol.owner == owner) ++ordinal;
    }
    return ordinal;
}

// The index of a projection, an enum field order or a borrow path as the
// writer spells it: decimal digits only, without a sign, spaces or a
// leading zero (canonical), in range of size_t. A reader refuses any other
// spelling (E0706), so that one index has one spelling. Source text, which
// may be written `t[01]`, is read with `leading_zeros`.
inline std::optional<std::size_t> aggregate_index(std::string_view text, bool leading_zeros = false) {
    if (text.empty()) return std::nullopt;
    if (!leading_zeros && text.size() > 1 && text.front() == '0') return std::nullopt;
    std::size_t result = 0;
    const auto end = text.data() + text.size();
    const auto [next, error] = std::from_chars(text.data(), end, result);
    if (error != std::errc{} || next != end) return std::nullopt;
    return result;
}

// Named constructor operands follow source order. The comma-separated
// indices give their destination fields; an empty string means identity.
inline std::optional<std::vector<std::size_t>> enum_field_order(std::string_view text, std::size_t count) {
    std::vector<std::size_t> order;
    order.reserve(count);
    if (text.empty()) {
        for (std::size_t i = 0; i < count; ++i) order.push_back(i);
        return order;
    }
    std::vector<bool> seen(count);
    for (;;) {
        const auto comma = text.find(',');
        const auto index = aggregate_index(text.substr(0, comma));
        if (!index || *index >= count || seen[*index]) return std::nullopt;
        seen[*index] = true;
        order.push_back(*index);
        if (comma == std::string_view::npos) break;
        text.remove_prefix(comma + 1);
    }
    if (order.size() != count) return std::nullopt;
    return order;
}

} // namespace neura
