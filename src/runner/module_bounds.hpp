#pragma once

#include "nvr/image.hpp"

#include <algorithm>
#include <map>
#include <vector>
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

    // The cost of a block is 1 plus the most expensive exit; a call exit
    // adds its callee's entry block and the call's continuation. Each block
    // is solved once, with an explicit stack, so the result depends neither
    // on the order in which blocks are reached nor on how deep a path is.
    // A block met again while it is still being solved closes a cycle.
    using Location = std::pair<std::uint32_t, std::uint32_t>;
    enum class State : std::uint8_t { Solving, Solved };
    struct Entry {
        State state = State::Solving;
        std::uint64_t cost = 0;
    };
    std::map<Location, Entry> costs;
    const auto successors = [&](Location at) {
        std::vector<Location> next;
        const auto& fn = image.functions.at(at.first);
        for (const auto& exit : fn.blocks.at(at.second).exits) {
            using enum nvr::ExitKind;
            switch (exit.kind) {
            case Call:
                if (exit.target == image.entry) throw std::runtime_error("call into provider startup");
                next.emplace_back(exit.target, 0);
                [[fallthrough]];
            case Continue:
                next.emplace_back(at.first, exit.resume);
                break;
            case Return: case Trap: case MessageTrap: break;
            case Host:
                if (at.first != image.entry) throw std::runtime_error("host request inside provider operation");
                break;
            default: throw std::runtime_error("provider operation requires state or scheduling");
            }
        }
        return next;
    };
    const auto solve = [&](Location at) {
        const auto& fn = image.functions.at(at.first);
        std::uint64_t longest = 0;
        for (const auto& exit : fn.blocks.at(at.second).exits) {
            using enum nvr::ExitKind;
            std::uint64_t steps = 1;
            if (exit.kind == Call) steps += costs.at({exit.target, 0}).cost;
            if (exit.kind == Call || exit.kind == Continue) steps += costs.at({at.first, exit.resume}).cost;
            if (steps > limit) throw std::runtime_error("static step bound exceeds runner limit");
            longest = std::max(longest, steps);
        }
        if (!at.second && fn.max_steps && longest > fn.max_steps)
            throw std::runtime_error("cannot establish declared .MaxSteps");
        return longest;
    };
    const auto visit = [&](std::uint32_t function, std::uint32_t block) -> std::uint64_t {
        struct Frame {
            Location at;
            std::vector<Location> next;
            std::size_t index = 0;
        };
        const Location root{function, block};
        if (const auto found = costs.find(root); found != costs.end()) {
            if (found->second.state == State::Solving) throw std::runtime_error("cyclic control flow in provider");
            return found->second.cost;
        }
        costs.emplace(root, Entry{});
        std::vector<Frame> stack;
        stack.push_back({root, successors(root)});
        while (!stack.empty()) {
            auto& frame = stack.back();
            if (frame.index == frame.next.size()) {
                auto& entry = costs.at(frame.at);
                entry.cost = solve(frame.at);
                entry.state = State::Solved;
                stack.pop_back();
                continue;
            }
            const auto next = frame.next[frame.index++];
            const auto [found, fresh] = costs.emplace(next, Entry{});
            if (!fresh) {
                if (found->second.state == State::Solving) throw std::runtime_error("cyclic control flow in provider");
                continue;
            }
            auto successors_of_next = successors(next);
            stack.push_back({next, std::move(successors_of_next)});
        }
        return costs.at(root).cost;
    };
    Bounds result;
    result.maximum = result.start = visit(image.entry, 0);
    constexpr std::string_view prefix = "neura.module.";
    for (const auto& op : image.callbacks) {
        if (op.function == image.entry || !op.name.starts_with(prefix) || op.interface_version != 1)
            throw std::runtime_error("unexpected provider callback");
        const auto bound = visit(op.function, 0);
        result.operations.emplace(op.name.substr(prefix.size()), bound);
        result.maximum = std::max(result.maximum, bound);
    }
    return result;
}

} // namespace neura::modules
