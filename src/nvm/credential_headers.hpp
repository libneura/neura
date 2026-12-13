#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace neura::nvm {

// Keep raw copies of request credentials out of the worker log and the
// exported trace, even if a handler copies a token into an error message.
// Bound the search work for a request with many cookies. Above the limit
// suppress the whole record. Arbitrary application data is still private.
class CredentialHeaders {
public:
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
        return overflow_ || std::ranges::any_of(values_, [&](auto& value) { return text.find(value) != text.npos; });
    }

private:
    std::vector<std::string> values_;
    bool overflow_ = false;
    void remember(std::string_view text) {
        while (text.starts_with(' ') || text.starts_with('\t')) text.remove_prefix(1);
        while (text.ends_with(' ') || text.ends_with('\t')) text.remove_suffix(1);
        if (text.empty()) return;
        if (values_.size() == 16) overflow_ = true;
        else values_.emplace_back(text);
    }
};

} // namespace neura::nvm
