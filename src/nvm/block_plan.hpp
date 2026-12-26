#pragma once

#include "nvm/tier1.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace neura::jit {
class Program;
}

namespace neura::nvm {

// What a step needs from a block beyond the image's own fields, decoded
// the first time the block runs: the selector width and each graph
// input's lane count, which starts at `first_input` in the run's input lanes.
struct BlockPlan {
    bool decoded = false;
    std::uint32_t selector_lanes = 0;
    std::size_t first_input = 0;
    // How tier 1 evaluates the block (src/nvm/tier1.hpp). Empty and
    // Wired graphs have no neurons: no outputs, or outputs that are
    // input lanes, starting at `first_wire` in the wire sources. Lifted
    // runs `lifted`. Counting blocks run by reference until the image's
    // count of their executions (TierCache::count) reaches `threshold`;
    // Reference blocks stay there.
    enum class Tier : std::uint8_t { Reference, Counting, Lifted, Wired, Empty };
    Tier tier = Tier::Reference;
    // Tier 2: the region entered here (tier2_steps.inc), once settled;
    // until then, arrivals are counted toward `region_threshold`.
    enum class RegionState : std::uint8_t { Unknown, Counting, Settled };
    RegionState region_state = RegionState::Unknown;
    bool single_frame = false;
    std::uint64_t region_threshold = 0;
    const tier2::Region* region = nullptr;
    // For a function program (region->program): the entry at this block.
    std::uint32_t program_entry = 0;
#ifndef NEURA_WASM_RUNTIME
    // Its native code (src/jit), or null, for `native_region`.
    const tier2::Region* native_region = nullptr;
    const jit::Program* native = nullptr;
#endif
    // --tier-stats: steps of the region entered here, and regions that
    // deoptimized at or left to this block.
    std::uint64_t region_steps = 0;
    std::uint64_t region_deopts = 0;
    std::uint64_t region_leaves = 0;
    std::uint64_t threshold = 0;
    std::size_t first_wire = 0;
    const lift::LoweredBlock* lifted = nullptr;
    std::uint64_t reference_steps = 0;
};

// The input lane a wired output lane is.
struct WireSource {
    std::uint32_t input;
    std::uint32_t bit;
};

// Every block's plan, decoded ahead of the runs (TierCache::prepare_plans).
// They depend on the image and the cache's options and settled proofs alone.
// One run at most uses them (TierCache::take_prepared_plans), and writes
// what it learns into them as it would into plans of its own.
//
// The tier cache owns them, as it owns the lowered blocks they point to, and
// outlives every run that uses it. The cache is also their key: it serves one
// image object (a run with another is refused) and one set of options, and
// they hold nothing that depends on the processor, for native code enters a
// plan only while a run goes on. They are published complete or not at all: a
// cache whose preparation failed has none, and its runs, the workers of the
// server's zygote included, decode as they go.
struct PreparedPlans {
    std::vector<BlockPlan> plans;
    // Where each function's plans start in `plans`.
    std::vector<std::size_t> first;
    // What the plans' `first_input` and `first_wire` index.
    std::vector<std::uint8_t> input_lanes;
    std::vector<WireSource> wire_sources;
    // The largest scratch any block needs, which a run reserves once.
    std::size_t inputs = 0;
    std::size_t outputs = 0;
    std::size_t registers = 0;
    std::size_t assignments = 0;
    std::size_t arguments = 0;
};

} // namespace neura::nvm
