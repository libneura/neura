#pragma once

#include "nvm/parallel_trace.hpp"

#include <string>

namespace neura::server::service_replay {

// Test-only isolated bodyless SDK request profile. Protocol frames are
// validated in memory; neither path opens a socket, database or file.
struct Identity {
    std::span<const std::uint8_t> assign;
    std::span<const std::uint8_t> body_end;
};
struct Report {
    std::uint64_t provider_boundaries;
    std::uint64_t real_adapter_calls; // Calls into an in-memory exchange on recording only.
    nvm::parallel_trace::Manifest response_intent;
};
struct Capture {
    Report report;
    std::vector<std::uint8_t> trace;
    std::string buffered_body; // Capture only; replay never delivers a response.
};
Capture record(std::span<const std::uint8_t> image, Identity identity, std::size_t events);
Report replay(std::span<const std::uint8_t> image, Identity identity,
              std::span<const std::uint8_t> trace, std::size_t events);

} // namespace neura::server::service_replay
