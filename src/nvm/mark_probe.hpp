#pragma once

#ifndef NEURA_WASM_RUNTIME
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace neura::nvm::detail {

// Bounded, immutable input for a native background mark verification job.
// The job receives only copied handles; no reference can point at a Heap,
// State, interpreter frame, host value or JIT allocation on the VM thread.
struct MarkSnapshot {
    static constexpr std::size_t max_handles = 16'384;
    static constexpr std::size_t max_edges = 65'536;
    static constexpr std::size_t max_roots = 16'384;

    struct Node {
        std::uint64_t handle;
        std::uint32_t first_edge;
        std::uint32_t edge_end;
    };
    std::vector<Node> nodes;
    std::vector<std::uint64_t> edges;
    std::vector<std::uint64_t> roots;

    // Input nodes are in ascending handle order. Make an exact reachability
    // set for this epoch. A stale handle or nil has no entry in the snapshot.
    [[nodiscard]] std::vector<std::uint64_t> reachable() const { return reachable_from(roots); }

    [[nodiscard]] std::vector<std::uint64_t> reachable_from(std::span<const std::uint64_t> initial) const {
        std::vector<std::uint8_t> marked(nodes.size(), 0);
        std::vector<std::size_t> pending;
        const auto visit = [&](std::uint64_t h) {
            if (!h) return;
            const auto at = std::lower_bound(nodes.begin(), nodes.end(), h,
                [](const Node& n, std::uint64_t handle) { return n.handle < handle; });
            if (at == nodes.end() || at->handle != h) return;
            const auto index = static_cast<std::size_t>(at - nodes.begin());
            if (!std::exchange(marked[index], 1)) pending.push_back(index);
        };
        for (const auto handle : initial) visit(handle);
        while (!pending.empty()) {
            const auto at = pending.back();
            pending.pop_back();
            const auto& node = nodes[at];
            for (auto i = node.first_edge; i < node.edge_end; ++i) visit(edges[i]);
        }
        std::vector<std::uint64_t> result;
        for (std::size_t i = 0; i < marked.size(); ++i) {
            if (marked[i]) result.push_back(nodes[i].handle);
        }
        return result;
    }
};

// An off-thread checker, not a collector policy. No result owns or retires
// live storage. The serial VM is the oracle for every captured epoch.
class MarkProbe {
public:
    enum class Result { None, Match, Mismatch, Skipped };

    [[nodiscard]] bool pending() const { return result_.valid(); }
    [[nodiscard]] bool available() const { return !unavailable_; }

    // At most one job per opted-in execution. A thread failure simply skips
    // verification for this execution; the serial collector still runs.
    [[nodiscard]] bool start(std::shared_ptr<const MarkSnapshot> snapshot, std::vector<std::uint64_t> expected) {
        if (pending() || unavailable_) return false;
        try {
            // Shared ownership is of immutable, copied handles only.
            result_ = std::async(std::launch::async, [snapshot] { return snapshot->reachable(); });
            snapshot_ = std::move(snapshot);
            expected_ = std::move(expected);
            return true;
        } catch (const std::system_error&) {
            unavailable_ = true;
        } catch (const std::bad_alloc&) {
            unavailable_ = true;
        }
        return false;
    }

    [[nodiscard]] Result finish(bool wait) {
        if (!pending()) return Result::None;
        if (!wait && result_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return Result::None;
        try {
            const auto actual = result_.get();
            snapshot_.reset();
            return actual == expected_ ? Result::Match : Result::Mismatch;
        } catch (const std::bad_alloc&) {
            snapshot_.reset();
            return Result::Skipped;
        }
    }

private:
    std::shared_ptr<const MarkSnapshot> snapshot_;
    std::vector<std::uint64_t> expected_;
    std::future<std::vector<std::uint64_t>> result_;
    bool unavailable_ = false;
};

} // namespace neura::nvm::detail
#endif
