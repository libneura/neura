#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace neura {

// Explicit inputs to one lowering, independent of the build host.
struct BuildInputs {
    std::string name = "program";
    std::string kind = "program";
    std::vector<std::string> roots{};
    std::map<std::string, std::pair<std::string, std::string>> options{};
    std::size_t steps = 1'000'000;
    std::size_t cells = 1'000'000;
};

} // namespace neura
