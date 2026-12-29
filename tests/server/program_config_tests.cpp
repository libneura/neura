// What of its configuration a host shows its programs
// (src/server/program_config.hpp): for every key the same value, or none, as
// a lookup in the whole configuration behind the filter of the host's keys.
#include "server/program_config.hpp"

#include <iostream>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using neura::server::ProgramConfig;

// The filter and the lookup as neura.app.config had them before ProgramConfig,
// written out again so that a change of either shows.
std::optional<std::string_view> reference(const ProgramConfig::Config& config, std::string_view key) {
    if (key.substr(0, 4) == "sql." || key.substr(0, 5) == "auth." || key.substr(0, 9) == "sessions." ||
        key.find('\0') != key.npos) {
        return std::nullopt;
    }
    const auto found = config.find(key);
    if (found == config.end()) return std::nullopt;
    return found->second;
}

std::string shown(std::string_view key) {
    std::string text;
    for (const char byte : key) text += byte == '\0' ? std::string("\\0") : std::string(1, byte);
    return "'" + text + "'";
}

std::vector<std::string> variants(const std::string& key) {
    std::vector<std::string> made;
    for (std::size_t length = 0; length <= key.size(); ++length) {
        const auto prefix = key.substr(0, length);
        for (const std::string& end : {std::string(), std::string("."), std::string("x"), std::string(1, '\0')}) {
            made.push_back(prefix + end);
        }
        made.push_back(key.substr(length));
        auto other = key;
        if (length < key.size()) {
            other[length] = static_cast<char>(other[length] ^ 0x20); // The other case of a letter.
            made.push_back(other);
            other[length] = '\0';
            made.push_back(other);
        }
    }
    auto upper = key;
    for (char& byte : upper) {
        if (byte >= 'a' && byte <= 'z') byte = static_cast<char>(byte - 0x20);
    }
    made.push_back(upper);
    made.push_back(" " + key);
    return made;
}

} // namespace

int main() {
    try {
        const std::vector<std::string> own = {
            "sql.main.url", "sql.", "auth.login.secret", "auth.", "sessions.key", "sessions.", "sessions.origin",
            "origin", "greeting", "sql", "auth", "sessions", "SQL.main", "Auth.x", "sqlite", "author", "session.x",
            "my.sql.url", "log.credential_cookies", "caf\xc3\xa9", "\xff\xfe", "a", "b", "aa", "",
            std::string("nul\0key", 7), std::string("\0", 1), std::string("sql.\0", 5)};
        std::mt19937_64 random(20261231);
        std::size_t found = 0, refused = 0;
        for (int round = 0; round < 300; ++round) {
            ProgramConfig::Config config;
            std::vector<std::string> keys;
            const auto add = [&](const std::string& key) {
                for (auto& variant : variants(key)) keys.push_back(std::move(variant));
            };
            for (const auto& key : own) {
                add(key);
                if (random() % 3 != 0) config[key] = "value of " + key;
            }
            for (int i = 0; i < 40; ++i) {
                static constexpr std::string_view parts[] = {"sql.", "auth.", "sessions.", "s", "a", ".", "key", "Q", "\xc3\xa9"};
                std::string key;
                for (auto count = random() % 5; count != 0; --count) key += parts[random() % std::size(parts)];
                if (random() % 8 == 0) key += static_cast<char>(random());
                add(key);
                if (random() % 2 != 0) config[key] = std::string(random() % 40, 'v');
            }
            // Half of the variants have a value too, so that a wrong answer
            // is not merely an unknown key.
            for (const auto& key : keys) {
                if (random() % 2 != 0) config.try_emplace(key, "variant " + key);
            }
            const auto before = config;
            const ProgramConfig programs(config);
            for (const auto& key : keys) {
                const auto expected = reference(config, key);
                const auto actual = programs.find(key);
                if (actual != expected) throw std::runtime_error("another answer for " + shown(key));
                if (ProgramConfig::hidden(key) && actual) throw std::runtime_error("a hidden key: " + shown(key));
                found += actual.has_value();
                refused += !actual && config.contains(key);
            }
            if (config != before) throw std::runtime_error("the configuration changed");
        }
        if (ProgramConfig(ProgramConfig::Config{}).find("")) throw std::runtime_error("a value of no configuration");
        if (found < 10000 || refused < 10000) throw std::runtime_error("too few keys that are shown or refused");
    } catch (const std::exception& error) {
        std::cerr << "program config: " << error.what() << '\n';
        return 1;
    }
    std::cout << "program config tests passed\n";
}
