#pragma once

#ifdef __linux__
#include "server/scoped_stream_wire.hpp"

namespace neura::server::reviewed_lookup_credit {
using Clock=ScopedStreamLease::Clock;
using Control=scoped_stream_wire::Control;
inline constexpr std::uint32_t slot=2;
inline constexpr auto challenge_lifetime=std::chrono::milliseconds(350);
inline constexpr std::size_t probe_bytes=16, ack_bytes=40, wall_bytes=24+worker::MuxClock::anchor_size;
// Old profiles retain lower fixed cutoffs. The new capability has one
// absolute independent outer bound on each side; ACKs can't move either.
inline constexpr auto host_initial=std::chrono::milliseconds(3500);
inline constexpr auto child_initial=std::chrono::seconds(4);
inline constexpr auto hard_wall=std::chrono::seconds(7);

inline std::vector<std::uint8_t> probe(std::uint64_t generation,std::uint64_t challenge) {
    std::vector<std::uint8_t> out;
    worker::mux::append_le(out,generation,8);
    worker::mux::append_le(out,challenge,8);
    return out;
}
inline std::optional<std::uint64_t> parse_probe(std::span<const std::uint8_t> bytes,std::uint64_t generation) {
    if (!generation || bytes.size()!=probe_bytes || worker::mux::read_le(bytes.first(8))!=generation) return {};
    const auto challenge=worker::mux::read_le(bytes.last(8));
    return challenge ? std::optional(challenge) : std::nullopt;
}
inline std::vector<std::uint8_t> ack(const nvm::Execution::ScopedAppCredit& credit,std::uint64_t challenge) {
    auto out=probe(credit.generation,challenge);
    for (auto v:{credit.charged,credit.ceiling,ScopedStreamProfileV2::lifetime_steps})
        worker::mux::append_le(out,v,8);
    return out;
}
inline std::optional<nvm::Execution::ScopedAppCredit> parse_ack(std::span<const std::uint8_t> bytes,
        std::uint64_t generation,std::uint64_t challenge,std::uint64_t minimum_charge,std::uint64_t requested) {
    if (bytes.size()!=ack_bytes || !challenge || !requested || requested>nvm::Execution::max_scoped_app_credit ||
        parse_probe(bytes.first(probe_bytes),generation)!=challenge) return {};
    const auto charged=worker::mux::read_le(bytes.subspan(16,8));
    const auto ceiling=worker::mux::read_le(bytes.subspan(24,8));
    const auto hard=worker::mux::read_le(bytes.subspan(32,8));
    if (hard!=ScopedStreamProfileV2::lifetime_steps || charged<minimum_charge || charged>=hard ||
        requested>hard-charged || ceiling!=charged+requested) return {};
    return nvm::Execution::ScopedAppCredit{generation,charged,ceiling};
}
inline std::vector<std::uint8_t> wall_ack(std::uint64_t generation,std::uint64_t challenge,
                                         std::uint64_t duration,const worker::MuxClock::Anchors& bank) {
    auto out=probe(generation,challenge);
    worker::mux::append_le(out,duration,8);
    const auto encoded=worker::MuxClock::encode_anchor(bank);
    out.insert(out.end(),encoded.begin(),encoded.end());
    return out;
}
inline std::optional<worker::MuxClock::Anchors> parse_wall_ack(std::span<const std::uint8_t> bytes,
        std::uint64_t generation,std::uint64_t challenge,std::uint64_t duration,
        const worker::MuxClock::Anchors& old) {
    if (bytes.size()!=wall_bytes || !challenge || !duration ||
        duration>static_cast<std::uint64_t>(scoped_stream_wire::lease_window_ns) ||
        parse_probe(bytes.first(probe_bytes),generation)!=challenge ||
        worker::mux::read_le(bytes.subspan(16,8))!=duration) return {};
    const auto bank=worker::MuxClock::decode_anchor(bytes.subspan(24));
    return bank && scoped_stream_wire::next_bank(old,*bank) ? bank : std::nullopt;
}

} // namespace neura::server::reviewed_lookup_credit
#endif
