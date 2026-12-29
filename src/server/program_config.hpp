#pragma once

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace neura::server {

// The part of a host's configuration that its programs may read
// (neura.app.config), in an order that a lookup compares quickly: by length,
// then by bytes. It refers to the configuration, which must outlive it and
// stay as it is.
class ProgramConfig {
public:
    using Config = std::map<std::string, std::string, std::less<>>;

    // The host's own keys, which no program reads, and no key at all.
    static bool hidden(std::string_view key) {
        return key.starts_with("sql.") || key.starts_with("auth.") || key.starts_with("sessions.") ||
               key.find('\0') != key.npos;
    }

    explicit ProgramConfig(const Config& config) {
        for (const auto& [key, value] : config) {
            if (!hidden(key)) entries_.push_back({key, value});
        }
        std::ranges::sort(entries_, before, &Entry::key);
    }

    // The value of `key`; nothing for a hidden key, as for an unknown one.
    std::optional<std::string_view> find(std::string_view key) const {
        const auto found = std::ranges::lower_bound(entries_, key, before, &Entry::key);
        if (found == entries_.end() || found->key != key) return std::nullopt;
        return found->value;
    }

private:
    struct Entry {
        std::string_view key;
        std::string_view value;
    };
    static bool before(std::string_view a, std::string_view b) {
        return a.size() != b.size() ? a.size() < b.size() : a < b;
    }

    std::vector<Entry> entries_;
};

} // namespace neura::server
