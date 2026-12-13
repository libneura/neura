#pragma once

#include "nvm/parallel_trace.hpp"

namespace neura::server::scoped_app_replay {

// Test-only, fixed three-request shared-heap App profile. No socket,
// external provider, real clock, or retained real request data is accepted.
struct Report {
    std::uint64_t logical_events;
    std::uint64_t dispatches;
    unsigned scoped_requests, peak_pending, replies, timed_out, cancelled_completions;
    nvm::parallel_trace::Manifest schedule_digest;
    bool operator==(const Report&) const = default;
};

struct Capture {
    Report report;
    std::vector<std::uint8_t> bytes;
};

Capture record(std::span<const std::uint8_t> image, std::size_t capacity);
Report replay(std::span<const std::uint8_t> image, std::span<const std::uint8_t> trace, std::size_t capacity);

} // namespace neura::server::scoped_app_replay
