#pragma once

#include "options.hpp"

namespace neura::cli {

// Compare the current server signatures to an existing contract lock.
void check_contracts(const fs::path& lock, const std::string& description);
int contracts(Options options);

} // namespace neura::cli
