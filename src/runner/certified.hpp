#pragma once

#include "module_archive.hpp"

#include <map>

namespace neura::modules {

// Only these verified rows survive admission. A call cannot load additional
// code, consult provider state, or return a value outside its declared type.
struct Operation {
    std::vector<std::size_t> dimensions;
    std::vector<std::uint32_t> results;

    std::uint32_t lookup(std::span<const std::uint32_t> args) const;
};

using Certified = std::map<std::string, Operation>;
Certified certify(const Archive& archive, std::string_view expected, std::string_view profiles, std::uint64_t limit);

} // namespace neura::modules
