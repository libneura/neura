#pragma once

#ifdef __linux__

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace neura::server {

// Numeric, bounded and host-local. No request labels, payload, identity or
// response body is retained. The mailbox calls this under its existing lock;
// readers never hold that lock across export or external I/O.
struct PreparedAppCounters {
    enum class Refusal : std::size_t { Expired, RequestSize, Budget, Draining, NoSlot, Count };
    static constexpr std::array<std::uint64_t, 6> latency_upper_us{1000, 5000, 25000, 100000, 500000, 1000000};
    using Histogram = std::array<std::uint64_t, latency_upper_us.size() + 1>;

    bool enabled = false, draining = false, saturated = false;
    std::uint64_t accepted = 0, released = 0;
    std::array<std::uint64_t, static_cast<std::size_t>(Refusal::Count)> refused{};
    // Four mutually exclusive credit states. A physical assignment remains
    // active even after its HTTP responder cancels until ACK or owning reap.
    std::uint32_t prepared = 0, queued = 0, active = 0, awaiting_writer = 0;
    Histogram writer_decision_us{}, credit_lifetime_us{};

    void increase(std::uint64_t& counter) noexcept {
        if (counter == std::numeric_limits<std::uint64_t>::max()) saturated = true;
        else ++counter;
    }

    template<class Duration>
    void latency(Histogram& histogram, Duration elapsed) noexcept {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
        std::size_t bucket = 0;
        while (bucket < latency_upper_us.size() && us > static_cast<std::int64_t>(latency_upper_us[bucket])) ++bucket;
        increase(histogram[bucket]);
    }
};

} // namespace neura::server

#endif
