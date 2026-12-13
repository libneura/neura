#pragma once

#include "nvr/image.hpp"

#include <algorithm>
#include <map>
#include <stdexcept>

namespace neura::modules {

// NVM charges once per block. Follow every alternative, even one the
// circuit may never take. A call pays for its callee AND its continuation.
// No scheduler, state operation, kernel or external service can contribute
// an unaccounted cost. The ready request suspends the entry permanently.
struct Bounds {
    std::uint64_t start = 0;
    std::map<std::string, std::uint64_t> operations;
    std::uint64_t maximum = 0;
};

inline Bounds static_bounds(const nvr::Image& image) {
    constexpr std::uint64_t limit = 100'000'000;
    if (image.native_library || image.transferable_layouts || image.imports.size() != 1 ||
        image.imports.front().name != "neura.modules.ready")
        throw std::runtime_error("direct injection requires a capability-free serial image");

    using Location = std::pair<std::uint32_t, std::uint32_t>;
    std::map<Location, std::uint64_t> costs;
    const auto visit = [&](auto&& self, std::uint32_t function, std::uint32_t block,
                           unsigned depth) -> std::uint64_t {
        if (depth > 512) throw std::runtime_error("static bound depth limit exceeded");
        const auto [it, fresh] = costs.emplace(Location{function, block}, 0);
        if (!fresh) {
            if (!it->second) throw std::runtime_error("cyclic control flow in provider");
            return it->second;
        }
        const auto& fn = image.functions.at(function);
        std::uint64_t longest = 0;
        for (const auto& exit : fn.blocks.at(block).exits) {
            using enum nvr::ExitKind;
            std::uint64_t steps = 1;
            switch (exit.kind) {
            case Call:
                if (exit.target == image.entry) throw std::runtime_error("call into provider startup");
                steps += self(self, exit.target, 0, depth + 1);
                [[fallthrough]];
            case Continue:
                steps += self(self, function, exit.resume, depth + 1);
                break;
            case Return: case Trap: case MessageTrap: break;
            case Host:
                if (function != image.entry) throw std::runtime_error("host request inside provider operation");
                break;
            default: throw std::runtime_error("provider operation requires state or scheduling");
            }
            if (steps > limit) throw std::runtime_error("static step bound exceeds runner limit");
            longest = std::max(longest, steps);
        }
        if (!block && fn.max_steps && longest > fn.max_steps)
            throw std::runtime_error("cannot establish declared .MaxSteps");
        return it->second = longest;
    };
    Bounds result;
    result.maximum = result.start = visit(visit, image.entry, 0, 0);
    constexpr std::string_view prefix = "neura.module.";
    for (const auto& op : image.callbacks) {
        if (op.function == image.entry || !op.name.starts_with(prefix) || op.interface_version != 1)
            throw std::runtime_error("unexpected provider callback");
        const auto bound = visit(visit, op.function, 0, 0);
        result.operations.emplace(op.name.substr(prefix.size()), bound);
        result.maximum = std::max(result.maximum, bound);
    }
    return result;
}

} // namespace neura::modules
