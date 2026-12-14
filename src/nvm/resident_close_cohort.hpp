#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace neura::nvm {
// Logical park ticks, never a native worker capability.
struct ResidentCloseEvent {
    enum class Kind : std::uint8_t { Open = 32, Park, Close, Wake };
    Kind kind;
    std::uint64_t actor, tick, channel, waiter, park, value;
    bool operator==(const ResidentCloseEvent&) const = default;
};

struct ResidentCloseCohort {
    std::uint64_t channel = 0;
    std::array<ResidentCloseEvent, 2> parked{};
    std::size_t count = 0;
    bool closed = false;

    [[nodiscard]] bool accepts(std::span<const ResidentCloseEvent> batch) const noexcept {
        using K = ResidentCloseEvent::Kind;
        if (batch.empty()) return false;
        const auto& e = batch.front();
        if (e.kind == K::Open)
            return batch.size() == 1 && !channel && e.channel && !e.actor && !e.waiter && !e.park && !e.value;
        if (!channel || e.channel != channel || closed) return false;
        if (e.kind == K::Park) {
            if (batch.size() != 1 || count == parked.size() || !e.actor || e.actor != e.waiter ||
                e.park != e.tick || !e.park || !e.value) return false;
            return !count || (parked[0].waiter != e.waiter && parked[0].value == e.value && parked[0].park < e.park);
        }
        if (e.kind != K::Close || count != parked.size() || batch.size() != count + 1 ||
            e.actor || e.waiter || e.park || e.value != count || e.tick <= parked.back().park) return false;
        for (std::size_t i = 0; i < count; ++i) {
            if (batch[i + 1] != ResidentCloseEvent{K::Wake, 0, e.tick, channel, parked[i].waiter, parked[i].park,
                                                    parked[i].value}) return false;
        }
        return true;
    }

    void published(std::span<const ResidentCloseEvent> batch) noexcept {
        using K = ResidentCloseEvent::Kind;
        const auto& e = batch.front();
        if (e.kind == K::Open) channel = e.channel;
        else if (e.kind == K::Park) parked[count++] = e;
        else closed = true;
    }
};
} // namespace neura::nvm
