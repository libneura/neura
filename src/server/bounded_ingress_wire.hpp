#pragma once

#ifdef __linux__
#include "server/worker_mux.hpp"

namespace neura::server::worker::bounded_ingress {

inline constexpr std::size_t body_limit = 256, chunk_limit = 64;
inline constexpr std::uint32_t credit_operation = 0x4e574d04;

// Route generation is the enclosing NWM2 authority. No new shared frame
// kind: the existing Call/Return binds one exact byte-range permit.
struct Credit {
    std::uint32_t call, offset, maximum;
    bool operator==(const Credit&) const = default;
};

inline std::vector<std::uint8_t> encode_credit(Credit credit) {
    std::vector<std::uint8_t> bytes;
    mux::append_le(bytes, credit.call, 4);
    mux::append_le(bytes, credit_operation, 4);
    mux::append_le(bytes, credit.offset, 4);
    mux::append_le(bytes, credit.maximum, 4);
    return bytes;
}

inline std::optional<Credit> decode_credit(std::span<const std::uint8_t> bytes) {
    if (bytes.size() != 16 || mux::read_le(bytes.subspan(4, 4)) != credit_operation) return {};
    const Credit credit{static_cast<std::uint32_t>(mux::read_le(bytes.first(4))),
                        static_cast<std::uint32_t>(mux::read_le(bytes.subspan(8, 4))),
                        static_cast<std::uint32_t>(mux::read_le(bytes.subspan(12, 4)))};
    if (!credit.call || credit.call > body_limit || !credit.maximum || credit.maximum > chunk_limit ||
        credit.offset >= body_limit || credit.maximum > body_limit - credit.offset) return {};
    return credit;
}

} // namespace neura::server::worker::bounded_ingress
#endif
