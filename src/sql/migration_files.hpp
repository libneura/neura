#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace neura::sql {

// Migrations (docs/runtime/Sql.md#migrations): files NNNN_name.sql numbered
// from 0001 without gaps, applied in order, each in its own transaction,
// recorded in neura_migrations.
struct Migration {
    std::uint32_t version = 0;
    std::string name;      // The file name without its number and extension.
    std::string file;      // The file name.
    std::string sql;
    std::string checksum;  // SHA-256 of the file, lowercase hexadecimal.
};

// Reads and checks a migration directory. On an invalid set, returns an
// E1044 message naming the file.
std::optional<std::string> read_migrations(const std::filesystem::path& directory, std::vector<Migration>& out);

// The same declarations can mean different types or nullability across
// providers. Pin the dialect with the ordered filenames and exact contents.
std::string migration_digest(const std::vector<Migration>& migrations, bool sqlite);

} // namespace neura::sql
