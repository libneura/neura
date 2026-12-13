#pragma once

#include "options.hpp"

namespace neura::cli {

// Which entries of the project's one lock a build owns: a server build the
// HTTP endpoints, a desktop build the .Bridge operations.
enum class ContractScope { All, Server, Desktop };

// Compare the current server signatures to an existing contract lock.
void check_contracts(const fs::path& lock, const std::string& description,
                     ContractScope scope = ContractScope::All);
// A build given a lock (--contracts-lock): a missing lock is E1042 unless the
// program has no endpoint; `update` (--contracts-lock-update) creates or
// replaces it, after the compatibility check when it exists.
void apply_contracts_lock(const fs::path& lock, const std::string& description, bool update,
                          ContractScope scope);
int contracts(Options options);

} // namespace neura::cli
