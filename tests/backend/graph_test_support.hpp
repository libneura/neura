#pragma once

#include "fixtures.hpp"
#include "nvm/tier3.hpp"

namespace neura::testing {

inline nvm::RunLimits graph_test_limits(const CorpusImage& item) {
    nvm::RunLimits limits;
    // Bound endless-loop fixtures as in the decompiler corpus tests.
    limits.max_steps = 2'000'000;
    limits.profile = true;
    if (item.label.starts_with("traps/range-heap-limit.nra")) {
        limits.max_heap_cells = 32;
    }
    return limits;
}

inline void check_same_trap(const nvm::Trap& actual, const nvm::Trap& expected, const std::string& label) {
    check(actual.kind == expected.kind, label + " trap kind");
    check_equal(actual.reason, expected.reason, label + " trap reason");
    check_equal(actual.detail, expected.detail, label + " trap detail");
    check_equal(actual.function, expected.function, label + " trap function");
    check_equal(actual.block, expected.block, label + " trap block");
    check(actual.callers == expected.callers, label + " trap callers");
}

inline void check_same_run(const nvm::RunResult& actual, const nvm::RunResult& expected, const std::string& label) {
    check_equal(actual.completed, expected.completed, label + " completed");
    check_equal(actual.status, expected.status, label + " status");
    check_same_trap(actual.trap, expected.trap, label);
    check_equal(actual.steps, expected.steps, label + " steps");
    check_equal(actual.host_requests, expected.host_requests, label + " host requests");
    check_equal(actual.peak_heap_cells, expected.peak_heap_cells, label + " peak heap cells");
    check_equal(actual.peak_stack_cells, expected.peak_stack_cells, label + " peak stack cells");
    check_equal(actual.live_stack_cells, expected.live_stack_cells, label + " live stack cells");
    check(actual.function_steps == expected.function_steps, label + " function steps");
}

inline void check_same_frames(const std::vector<nvm::Execution::Tier3Frame>& actual,
                              const std::vector<nvm::Execution::Tier3Frame>& expected, const std::string& label) {
    check_equal(actual.size(), expected.size(), label + " frame count");
    for (std::size_t i = 0; i < std::min(actual.size(), expected.size()); ++i) {
        const auto where = label + " frame " + std::to_string(i);
        check_equal(actual[i].function, expected[i].function, where + " function");
        check_equal(actual[i].block, expected[i].block, where + " block");
        check_equal(actual[i].return_slot, expected[i].return_slot, where + " return slot");
        check_equal(actual[i].return_block, expected[i].return_block, where + " return block");
        check_equal(actual[i].boundary, expected[i].boundary, where + " boundary");
        check(actual[i].initialized == expected[i].initialized, where + " initialized flags");
        // An uninitialized slot holds no value: its word is whatever the
        // frame's memory held when it was pushed (tier 3's native push
        // leaves it), so only initialized slots are compared.
        check_equal(actual[i].slots.size(), expected[i].slots.size(), where + " slot count");
        for (std::size_t s = 0; s < std::min(actual[i].slots.size(), expected[i].slots.size()); ++s) {
            if (s >= actual[i].initialized.size() || actual[i].initialized[s] == 0) continue;
            check_equal(actual[i].slots[s], expected[i].slots[s], where + " slot " + std::to_string(s));
        }
    }
}

inline void check_same_request(const nvm::HostRequest& actual, const nvm::HostRequest& expected,
                               const std::string& label) {
    check_equal(actual.sequence, expected.sequence, label + " request sequence");
    check_equal(actual.import, expected.import, label + " import");
    check(actual.arguments == expected.arguments, label + " request arguments");
}

// The graph `code` has for its function's start alone, made now if no run has
// entered there; null where the graph with every entry serves the start.
inline const nvm::tier3::Program* start_graph(const nvr::Image& image, const nvm::tier3::Program* code) {
    if (!code || !code->starts_apart()) return nullptr;
    nvm::tier3::EntryWork work;
    code->entry(image, 0, work);
    const auto& start = code->for_entry(0);
    return &start != code && start.ir.entries.size() == 1 ? &start : nullptr;
}

} // namespace neura::testing
