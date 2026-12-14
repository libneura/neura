#pragma once

#include "server/worker_mux.hpp"

#include <bit>
#include <limits>
#include <variant>

namespace neura::server::scoped_lookup_wire {

inline constexpr std::uint32_t call_code = 0x4e535601, return_code = 0x4e535602;
inline constexpr std::size_t call_bytes = 60, return_bytes = 64;

struct Identity {
    std::uint32_t call, slot;
    std::uint64_t domain, generation, task, scope, sequence;
    bool operator==(const Identity&) const = default;
};
struct Call { Identity id; std::uint64_t key; };
enum class Error : std::uint32_t { NotFound = 1, Busy = 2, Cancelled = 3, Rejected = 4 };
using Result = std::variant<std::int64_t, Error>;
struct Reply { Identity id; Result result; };

// Exactly one lookup on a route. External process/role/route authority is
// validated by the caller's authenticated NWM2 channel and admission record.
struct Admission {
    worker::MuxKey outer;
    std::uint32_t next_call, slot;
    std::uint64_t domain, generation, task, scope, minimum_sequence;
};

inline bool shaped(Identity id) {
    return id.call && id.slot < 2 && id.domain && id.generation && id.task && id.scope && id.sequence;
}
inline bool shaped(Error error) {
    return error >= Error::NotFound && error <= Error::Rejected;
}
inline bool shaped_key(std::uint64_t key) {
    return key <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
}
inline std::vector<std::uint8_t> prefix(Identity id, std::uint32_t code, std::size_t bytes) {
    std::vector<std::uint8_t> out;
    out.reserve(bytes);
    for (auto word : {id.call, code, id.slot}) worker::mux::append_le(out, word, 4);
    for (auto word : {id.domain, id.generation, id.task, id.scope, id.sequence}) worker::mux::append_le(out, word, 8);
    return out;
}
inline std::vector<std::uint8_t> encode(Call value) {
    if (!shaped(value.id) || !shaped_key(value.key)) return {};
    auto out = prefix(value.id, call_code, call_bytes);
    worker::mux::append_le(out, value.key, 8);
    return out;
}
inline std::vector<std::uint8_t> encode(Reply value) {
    const auto* code = std::get_if<Error>(&value.result);
    if (!shaped(value.id) || (code && !shaped(*code))) return {};
    auto out = prefix(value.id, return_code, return_bytes);
    worker::mux::append_le(out, code ? static_cast<std::uint32_t>(*code) : 0, 4);
    worker::mux::append_le(out, code ? 0 : std::bit_cast<std::uint64_t>(std::get<std::int64_t>(value.result)), 8);
    return out;
}
inline Identity identity(std::span<const std::uint8_t, 52> body) {
    const auto get = [body](std::size_t offset, std::size_t bytes) {
        return worker::mux::read_le(body.subspan(offset, bytes));
    };
    return {static_cast<std::uint32_t>(get(0,4)), static_cast<std::uint32_t>(get(8,4)),
            get(12,8), get(20,8), get(28,8), get(36,8), get(44,8)};
}
inline std::optional<Call> decode_call(const worker::MuxPacket& packet, const Admission& expected) {
    const auto body = packet.body;
    if (body.size() != call_bytes || packet.kind != worker::FrameKind::Call || packet.deadline ||
        packet.direction != worker::Direction::WorkerToHost || !expected.outer.generation ||
        packet.key != expected.outer || worker::mux::read_le(body.subspan(4,4)) != call_code)
        return {};
    const Call decoded{identity(body.first<52>()), worker::mux::read_le(body.subspan(52,8))};
    if (!shaped(decoded.id) || !shaped_key(decoded.key) ||
        decoded.id != Identity{expected.next_call, expected.slot, expected.domain, expected.generation,
                               expected.task, expected.scope, decoded.id.sequence} ||
        decoded.id.sequence <= expected.minimum_sequence)
        return {};
    return decoded;
}
inline std::optional<Reply> decode_reply(const worker::MuxPacket& packet, worker::MuxKey route, Identity receipt) {
    const auto body = packet.body;
    if (body.size() != return_bytes || packet.kind != worker::FrameKind::Return || packet.deadline ||
        packet.direction != worker::Direction::HostToWorker || !route.generation || packet.key != route ||
        worker::mux::read_le(body.subspan(4,4)) != return_code || !shaped(receipt) || identity(body.first<52>()) != receipt)
        return {};
    const auto tag = worker::mux::read_le(body.subspan(52,4));
    const auto bits = worker::mux::read_le(body.subspan(56,8));
    if (!tag) return Reply{receipt, std::bit_cast<std::int64_t>(bits)};
    const auto code = static_cast<Error>(tag);
    if (bits || !shaped(code)) return {};
    return Reply{receipt, code};
}

} // namespace neura::server::scoped_lookup_wire
