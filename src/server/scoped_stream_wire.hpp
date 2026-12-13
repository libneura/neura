#pragma once

#ifdef __linux__
#include "server/prepared_scoped_wire.hpp"
#include "server/scoped_stream_lease.hpp"

namespace neura::server::scoped_stream_wire {

using namespace worker;
using Lease = ScopedStreamLease;
inline constexpr std::uint32_t lanes = 2, control_slot = scoped_wire::control_slot;
inline constexpr MuxLimits limits{control_slot + 1, 2048, 6144, 8, 24, 1, Lease::bytes_limit};
inline constexpr std::string_view media = "text/plain; charset=utf-8";
inline constexpr std::uint32_t open_code = 0x4e535501;
inline constexpr std::uint32_t chunk_code = 0x4e535502;
inline constexpr std::uint32_t finish_code = 0x4e535503;
static_assert(lanes <= scoped_wire::app_slots);
static_assert(MuxClock::anchor_size <= limits.body_bytes);

// MuxClock rejects duplicate/expired/unknown tokens at consumption. The
// concrete rolling profile also requires no gap or reuse at bank replacement.
inline bool consecutive(const MuxClock::Anchors& bank) {
    if (!bank.front()) return false;
    for (std::size_t i = 1; i < bank.size(); ++i)
        if (bank[i - 1] == UINT64_MAX || bank[i] != bank[i - 1] + 1) return false;
    return true;
}

inline bool next_bank(const MuxClock::Anchors& old, const MuxClock::Anchors& fresh) {
    return old.back() != UINT64_MAX && fresh.front() == old.back() + 1 && consecutive(fresh);
}

struct Message {
    std::uint32_t call;
    Lease::Receipt receipt;
    bool success;
    bool operator==(const Message&) const = default;
};

inline std::vector<std::uint8_t> encode(const Message& value) {
    std::vector<std::uint8_t> output;
    const auto& id = value.receipt;
    mux::append_le(output, value.call, 4);
    mux::append_le(output, id.kind == Lease::Kind::Open ? open_code : id.kind == Lease::Kind::Chunk ? chunk_code : finish_code, 4);
    mux::append_le(output, id.request.domain, 8);
    mux::append_le(output, id.request.generation, 8);
    mux::append_le(output, id.request.slot, 4);
    mux::append_le(output, id.scope.task, 8);
    mux::append_le(output, id.scope.scope, 8);
    mux::append_le(output, id.sequence, 8);
    mux::append_le(output, value.success ? 1 : 0, 4);
    return output;
}

inline std::optional<Message> decode(std::span<const std::uint8_t> input) {
    if (input.size() != 56) return {};
    const auto call = static_cast<std::uint32_t>(mux::read_le(input.first(4)));
    const auto phase = mux::read_le(input.subspan(4, 4));
    if (!call || call > Lease::chunks_limit + 2 ||
        (phase != open_code && phase != chunk_code && phase != finish_code)) return {};
    const auto domain = mux::read_le(input.subspan(8, 8)), generation = mux::read_le(input.subspan(16, 8));
    const auto slot = static_cast<std::uint32_t>(mux::read_le(input.subspan(24, 4)));
    const auto task = mux::read_le(input.subspan(28, 8)), scope = mux::read_le(input.subspan(36, 8));
    const auto sequence = mux::read_le(input.subspan(44, 8)), ok = mux::read_le(input.subspan(52, 4));
    if (!domain || !generation || slot >= lanes || !task || !scope || ok > 1) return {};
    return Message{call, {{domain, generation, slot}, {task, scope}, sequence,
                          phase == open_code ? Lease::Kind::Open : phase == chunk_code ? Lease::Kind::Chunk : Lease::Kind::Finish},
                   ok == 1};
}

inline bool bad(MuxIo event) {
    return event == MuxIo::Closed || event == MuxIo::Error || event == MuxIo::Protocol;
}

} // namespace neura::server::scoped_stream_wire
#endif
