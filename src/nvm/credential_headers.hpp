#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace neura::nvm {

// Keep raw copies of request credentials out of the worker log and the
// exported trace, even if a handler copies a token into an error message.
// Only values of at least min_bytes count as credentials: a shorter cookie
// value (a=e) would otherwise match, and so blank, ordinary text. Every such
// value is remembered; the request's header-size limit bounds the work, so
// no count of cookies can evict a real credential or blank a whole record.
// Arbitrary application data is still private.
class CredentialHeaders {
public:
    static constexpr std::size_t min_bytes = 8;
    static constexpr std::string_view placeholder = "[redacted]";

    static bool field(std::string_view key) {
        return key == "authorization" || key == "proxy-authorization" || key == "cookie" ||
               key == "set-cookie" || key == "x-api-key" || key == "x-auth-token" || key == "x-csrf-token";
    }

    void collect(std::string_view key, std::string_view value) {
        if (key == "cookie" || key == "set-cookie") {
            while (!value.empty()) {
                const auto end = value.find(';');
                auto part = value.substr(0, end);
                const auto equals = part.find('=');
                if (equals != part.npos) part.remove_prefix(equals + 1);
                remember(part);
                if (end == value.npos || key == "set-cookie") break;
                value.remove_prefix(end + 1);
            }
        } else if (key == "authorization" || key == "proxy-authorization") {
            const auto space = value.find_first_of(" \t");
            remember(space == value.npos ? value : value.substr(space + 1));
        } else if (field(key)) {
            remember(value);
        }
    }

    bool empty() const { return values_.empty(); }
    bool mentions(std::string_view text) const {
        return std::ranges::any_of(values_, [&](auto& value) { return text.find(value) != text.npos; });
    }

    // The text with every occurrence of a remembered value replaced by the
    // placeholder; the rest of the text is kept.
    std::string redact(std::string_view text) const {
        if (!mentions(text)) return std::string(text);
        std::vector<bool> covered(text.size(), false);
        for (const auto& value : values_) {
            for (auto at = text.find(value); at != text.npos; at = text.find(value, at + 1))
                std::fill_n(covered.begin() + static_cast<std::ptrdiff_t>(at), value.size(), true);
        }
        std::string out;
        out.reserve(text.size());
        for (std::size_t i = 0; i < text.size();) {
            if (!covered[i]) {
                out += text[i++];
                continue;
            }
            out += placeholder;
            while (i < text.size() && covered[i]) ++i;
        }
        return out;
    }

private:
    std::vector<std::string> values_;
    void remember(std::string_view text) {
        while (text.starts_with(' ') || text.starts_with('\t')) text.remove_prefix(1);
        while (text.ends_with(' ') || text.ends_with('\t')) text.remove_suffix(1);
        if (text.size() < min_bytes) return;
        if (std::ranges::find(values_, text) == values_.end()) values_.emplace_back(text);
    }
};

} // namespace neura::nvm
