// The compiler, bundler and host share one migration order and digest.
// Reading these files needs no SQL engine or database.
#include "migration_files.hpp"
#include "platform/text.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>

namespace neura::sql {
namespace fs = std::filesystem;
namespace {

std::string e1044(const fs::path& directory, const std::string& reason) {
    return "invalid migration set in " + platform::utf8_path(directory) + ": " + reason;
}

bool only_space(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; });
}

std::string number_text(std::uint32_t version) {
    char text[16];
    std::snprintf(text, sizeof text, "%04u", version);
    return text;
}

} // namespace

std::optional<std::string> read_migrations(const fs::path& directory, std::vector<Migration>& out) {
    std::error_code error;
    if (!fs::is_directory(directory, error)) return e1044(directory, "it is not a directory");
    std::map<std::uint32_t, Migration> found;
    for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
        const auto& entry = *it;
        if (entry.path().extension() != ".sql") continue;
        const auto file = platform::utf8_path(entry.path().filename());
        const auto status = entry.symlink_status(error);
        if (error) return e1044(directory, "cannot inspect " + file);
        if (fs::is_symlink(status))
            return e1044(directory, "a migration must not be a symbolic link");
        if (!fs::is_regular_file(status)) return e1044(directory, file + " is not a regular file");
        const auto stem = file.substr(0, file.size() - 4);
        const bool shaped = stem.size() >= 6 && stem[4] == '_' &&
                            std::all_of(stem.begin(), stem.begin() + 4, [](char c) { return c >= '0' && c <= '9'; }) &&
                            std::all_of(stem.begin() + 5, stem.end(), [](char c) {
                                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                                       c == '_';
                            });
        if (!shaped) return e1044(directory, file + " does not match NNNN_name.sql");
        const auto version = static_cast<std::uint32_t>(std::stoul(stem.substr(0, 4)));
        if (version == 0) return e1044(directory, file + ": numbering starts at 0001");
        std::ifstream input(entry.path(), std::ios::binary);
        Migration migration;
        migration.version = version;
        migration.name = stem.substr(5);
        migration.file = file;
        char buffer[8192];
        while (input.read(buffer, sizeof buffer))
            migration.sql.append(buffer, sizeof buffer);
        if (!input.eof() || input.bad()) return e1044(directory, "cannot read " + file);
        migration.sql.append(buffer, static_cast<std::size_t>(input.gcount()));
        if (migration.sql.find('\0') != std::string::npos) return e1044(directory, file + " contains a NUL byte");
        if (only_space(migration.sql)) return e1044(directory, file + " is empty");
        migration.checksum = util::sha256_hex(migration.sql);
        if (const auto other = found.find(version); other != found.end()) {
            const auto& first = std::min(other->second.file, file);
            const auto& second = std::max(other->second.file, file);
            return e1044(directory, first + " and " + second + " repeat the number " + number_text(version));
        }
        found.emplace(version, std::move(migration));
    }
    if (error) return e1044(directory, "cannot list it: " + error.message());
    std::uint32_t expected = 1;
    for (auto& [version, migration] : found) {
        if (version != expected) {
            return e1044(directory, "number " + number_text(expected) + " is missing before " + migration.file);
        }
        ++expected;
        out.push_back(std::move(migration));
    }
    return std::nullopt;
}

std::string migration_digest(const std::vector<Migration>& migrations, bool sqlite) {
    std::string text = sqlite ? "neura-migrations-v2\nsqlite\n" : "neura-migrations-v2\npostgresql\n";
    for (const auto& migration : migrations)
        text += migration.file + " " + migration.checksum + "\n";
    return util::sha256_hex(text);
}

} // namespace neura::sql
