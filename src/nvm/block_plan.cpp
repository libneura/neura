#include "nvm/block_plan.hpp"

#include "nvr/format.hpp"

#include <algorithm>
#include <stdexcept>

namespace neura::nvm {

// Makes what a run's own decoding (Execution::State::block_plan, plan_tier)
// and the first arrival of the tier-2 dispatcher (region_for) would make.
void TierCache::prepare_plans() {
    if (options_.record_statistics) throw std::logic_error("prepared plans need a cache without statistics");
    // A run may hold the first ones.
    if (prepared_plans_) throw std::logic_error("the cache's plans are prepared already");
    auto prepared = std::make_shared<PreparedPlans>();
    prepared->plans.reserve(entries_.size());
    prepared->first.reserve(image_.functions.size());
    std::vector<WireSource> lanes;
    for (std::uint32_t f = 0; f < image_.functions.size(); ++f) {
        prepared->first.push_back(prepared->plans.size());
        const auto& blocks = image_.functions[f].blocks;
        for (std::uint32_t b = 0; b < blocks.size(); ++b) {
            const auto& block = blocks[b];
            auto& plan = prepared->plans.emplace_back();
            plan.decoded = true;
            plan.selector_lanes = block.exits.size() == 1 ? 0 : nvr::selector_lanes(block.exits.size());
            plan.first_input = prepared->input_lanes.size();
            lanes.clear();
            for (std::uint32_t i = 0; i < block.inputs.size(); ++i) {
                const auto count = nvr::lane_count(image_.types[block.inputs[i].type]);
                prepared->input_lanes.push_back(static_cast<std::uint8_t>(count));
                for (std::uint32_t bit = 0; bit < count; ++bit) lanes.push_back({i, bit});
            }
            prepared->inputs = std::max(prepared->inputs, block.inputs.size());
            for (const auto& exit : block.exits) {
                prepared->assignments = std::max(prepared->assignments, exit.assignments.size());
                prepared->arguments = std::max(prepared->arguments, exit.arguments.size());
            }
            const auto& graph = image_.graphs[block.graph];
            if (graph.nodes.empty() && graph.outputs.empty()) {
                if (block.exits.size() == 1) plan.tier = BlockPlan::Tier::Empty;
            } else if (graph.nodes.empty()) {
                plan.first_wire = prepared->wire_sources.size();
                for (const auto wire : graph.outputs) prepared->wire_sources.push_back(lanes.at(wire));
                plan.tier = BlockPlan::Tier::Wired;
            } else if (const auto found = lookup(f, b); !found.settled) {
                plan.tier = BlockPlan::Tier::Counting;
                plan.threshold = threshold(f, b);
            } else if (found.block) {
                plan.tier = BlockPlan::Tier::Lifted;
                plan.lifted = found.block;
                prepared->outputs = std::max(prepared->outputs, found.block->outputs.size());
                prepared->registers =
                    std::max(prepared->registers, found.block->input_widths.size() + found.block->code.size());
            }
            if (plan.tier == BlockPlan::Tier::Reference) {
                plan.region_state = BlockPlan::RegionState::Settled;
            } else if (plan.tier != BlockPlan::Tier::Counting) {
                plan.region_state = BlockPlan::RegionState::Counting;
                plan.region_threshold = region_threshold(f, b);
            }
        }
    }
    prepared_plans_ = std::move(prepared);
}

} // namespace neura::nvm
