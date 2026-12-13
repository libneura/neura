#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neura::nvm {

// Keep raw copies of request credentials out of the worker log and the
// exported trace, even if a handler copies a token into an error message.
//
// Which values are credentials: the values of the Authorization and
// Proxy-Authorization headers (the part after the scheme), of X-API-Key,
// X-Auth-Token and X-CSRF-Token, and of the cookies the host manages
// (__Host-neura_session, neura_session_dev and the legacy neura_session)
// and the cookies whose names the deployment lists (log.credential_cookies).
// Any other cookie is client data, not a credential: remembering it would
// let a client blank chosen text in its own log records. A trace, which is
// refused rather than edited, may instead count every cookie
// (Cookies::Every).
//
// Only values of at least min_bytes count: a shorter value would otherwise
// match, and so blank, ordinary text. At most max_values values and
// max_total_bytes bytes are remembered; beyond that, later values are not
// remembered (nothing else is blanked). collect_request() takes the
// authorization headers and the host's session cookies before the rest, so
// a flood of other values cannot push them out.
//
// Each search is linear in the text and the value (Knuth-Morris-Pratt), so
// redacting a bounded text costs at most max_values passes over it.
class CredentialHeaders {
public:
    static constexpr std::size_t min_bytes = 8;
    static constexpr std::size_t max_values = 64;
    static constexpr std::size_t max_total_bytes = 64 * 1024;
    static constexpr std::string_view placeholder = "[redacted]";
    static constexpr std::array<std::string_view, 3> session_cookies{"__Host-neura_session", "neura_session_dev",
                                                                      "neura_session"};

    enum class Cookies { Listed, Every };

    CredentialHeaders() = default;
    explicit CredentialHeaders(std::vector<std::string> listed, Cookies cookies = Cookies::Listed)
        : listed_(std::move(listed)), cookies_(cookies) {}

    static bool field(std::string_view key) {
        return key == "authorization" || key == "proxy-authorization" || key == "cookie" ||
               key == "set-cookie" || key == "x-api-key" || key == "x-auth-token" || key == "x-csrf-token";
    }

    // The names in a log.credential_cookies setting: separated by commas,
    // with spaces around each name ignored. Empty when one is not a cookie
    // name (an RFC 6265 token), so the caller can refuse the setting.
    static std::optional<std::vector<std::string>> cookie_names(std::string_view setting) {
        std::vector<std::string> names;
        while (true) {
            const auto comma = setting.find(',');
            auto name = setting.substr(0, comma);
            while (name.starts_with(' ')) name.remove_prefix(1);
            while (name.ends_with(' ')) name.remove_suffix(1);
            if (name.empty() || !std::ranges::all_of(name, token_character)) return std::nullopt;
            names.emplace_back(name);
            if (comma == setting.npos) return names;
            setting.remove_prefix(comma + 1);
        }
    }

    // All of a request's headers (lower-case names): the authorization
    // headers and the host's session cookies first, then the rest.
    template <typename Pairs>
    void collect_request(const Pairs& headers) {
        for (const bool first : {true, false})
            for (const auto& [key, value] : headers) collect(key, value, first);
    }

    // One header. With `first`, only the values that collect_request takes
    // first; without it, only the others. A single call with the default
    // takes both.
    void collect(std::string_view key, std::string_view value) {
        collect(key, value, true);
        collect(key, value, false);
    }

    void collect(std::string_view key, std::string_view value, bool first) {
        if (key == "cookie" || key == "set-cookie") {
            while (!value.empty()) {
                const auto end = value.find(';');
                auto part = value.substr(0, end);
                const auto equals = part.find('=');
                auto name = equals == part.npos ? std::string_view{} : part.substr(0, equals);
                while (name.starts_with(' ') || name.starts_with('\t')) name.remove_prefix(1);
                while (name.ends_with(' ') || name.ends_with('\t')) name.remove_suffix(1);
                if (equals != part.npos) part.remove_prefix(equals + 1);
                const bool session = std::ranges::find(session_cookies, name) != session_cookies.end();
                const bool listed = std::ranges::find(listed_, name) != listed_.end();
                if (session ? first : !first && (listed || cookies_ == Cookies::Every)) remember(part);
                if (end == value.npos || key == "set-cookie") break;
                value.remove_prefix(end + 1);
            }
        } else if (key == "authorization" || key == "proxy-authorization") {
            if (!first) return;
            const auto space = value.find_first_of(" \t");
            remember(space == value.npos ? value : value.substr(space + 1));
        } else if (field(key)) {
            if (!first) remember(value);
        }
    }

    bool empty() const { return values_.empty(); }
    // Whether a value was left out because the bounds were reached.
    bool overflowed() const { return overflowed_; }

    bool mentions(std::string_view text) const {
        return std::ranges::any_of(values_, [&](const Value& value) {
            bool found = false;
            search(value, text, [&](std::size_t) {
                found = true;
                return false;
            });
            return found;
        });
    }

    // The text with every occurrence of a remembered value replaced by the
    // placeholder; the rest of the text is kept. With `cut` (the text is
    // the start of a longer one), a value that the cut ends in the middle of
    // is replaced too.
    std::string redact(std::string_view text, bool cut = false) const {
        std::vector<bool> covered;
        for (const auto& value : values_) {
            std::size_t end_covered = 0;
            const auto cover = [&](std::size_t from, std::size_t to) {
                if (covered.empty()) covered.assign(text.size(), false);
                for (auto i = std::max(from, end_covered); i < to; ++i) covered[i] = true;
                end_covered = std::max(end_covered, to);
            };
            const auto matched = search(value, text, [&](std::size_t end) {
                cover(end - value.text.size(), end);
                return true;
            });
            if (cut && matched > 0) cover(text.size() - matched, text.size());
        }
        if (covered.empty()) return std::string(text);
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
    struct Value {
        std::string text;
        // The Knuth-Morris-Pratt failure function of text.
        std::vector<std::uint32_t> failure;
    };

    static bool token_character(char c) {
        if (c <= 32 || c >= 127) return false;
        return std::string_view("()<>@,;:\\\"/[]?={}").find(c) == std::string_view::npos;
    }

    // Calls found(end) after each occurrence of value in text, ending where
    // found returns false. Returns how many bytes of the value the end of
    // the text matches (the whole value when it ends with an occurrence).
    template <typename Found>
    static std::size_t search(const Value& value, std::string_view text, Found&& found) {
        const auto& pattern = value.text;
        std::size_t matched = 0;
        for (std::size_t i = 0; i < text.size(); ++i) {
            while (matched > 0 && text[i] != pattern[matched]) matched = value.failure[matched - 1];
            if (text[i] == pattern[matched]) ++matched;
            if (matched == pattern.size()) {
                if (!found(i + 1)) return matched;
                if (i + 1 == text.size()) return matched;
                matched = value.failure[matched - 1];
            }
        }
        return matched;
    }

    std::vector<std::string> listed_;
    Cookies cookies_ = Cookies::Listed;
    std::vector<Value> values_;
    std::size_t total_ = 0;
    bool overflowed_ = false;

    void remember(std::string_view text) {
        while (text.starts_with(' ') || text.starts_with('\t')) text.remove_prefix(1);
        while (text.ends_with(' ') || text.ends_with('\t')) text.remove_suffix(1);
        if (text.size() < min_bytes) return;
        if (std::ranges::find(values_, text, &Value::text) != values_.end()) return;
        if (values_.size() >= max_values || text.size() > max_total_bytes - total_) {
            overflowed_ = true;
            return;
        }
        Value value{std::string(text), std::vector<std::uint32_t>(text.size(), 0)};
        for (std::size_t i = 1, k = 0; i < text.size(); ++i) {
            while (k > 0 && text[i] != text[k]) k = value.failure[k - 1];
            if (text[i] == text[k]) ++k;
            value.failure[i] = static_cast<std::uint32_t>(k);
        }
        total_ += text.size();
        values_.push_back(std::move(value));
    }
};

} // namespace neura::nvm
