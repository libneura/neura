#pragma once

#include "parallel_workers.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace neura::nvr { struct Image; }
namespace neura::nvm {

// Internal bounded sibling protocol. The owner lends this interface to one
// Execution, outlives it, and does not reenter the VM from a callback.
struct ResidentSpawnCut {
    std::uint64_t next, live, child_scope, parent_wait, frame_count, regions, heap_cells;
    std::uint64_t submitted, retired, wakes, owning_claim, strict_parent_wait;
    std::uint64_t tick, steps, child_result, parent_join_slot, parent_value, joined_mask;
    bool parent_value_initialized;
    std::array<std::uint64_t, 3> queued, tasks, results, continuations;
    bool operator==(const ResidentSpawnCut&) const = default;
};

class ResidentSpawnAuthority {
public:
    virtual ~ResidentSpawnAuthority() = default;
    virtual void attach(const nvr::Image&, std::span<const std::string>) = 0;
    [[nodiscard]] virtual std::uint32_t children() const noexcept = 0;
    virtual void start(std::uint64_t incarnation) = 0;
    virtual void prepare_spawn(std::uint64_t scope, std::uint64_t tick, std::uint32_t function,
                               std::uint32_t block, std::uint32_t target, std::uint32_t operand, ResidentSpawnCut) = 0;
    [[nodiscard]] virtual bool grant_native_issue() const noexcept { return true; }
    virtual void publish_spawn(const ParallelWorkers::Task&) = 0;
    virtual void prepare_return(std::uint64_t child, std::uint64_t tick, std::uint32_t result, ParallelWorkers&,
                                const ParallelWorkers::Claim&,
                                const std::optional<ParallelWorkers::Claim>& previous, ResidentSpawnCut) = 0;
    virtual void publish_return() = 0;
    virtual void finish(std::uint32_t status) = 0;
    virtual void abandon() noexcept = 0;
    [[nodiscard]] virtual bool failed() const noexcept = 0;
};

} // namespace neura::nvm
