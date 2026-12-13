#pragma once

#include "server/worker_mux_clock.hpp"
#include "server/worker_mux_socket.hpp"

namespace neura::testing::scoped_wire {

namespace w = neura::server::worker;
using namespace std::chrono_literals;

// This additional stream is understood only by the distinct authenticated
// prepared fixture profile. It never enters an App scope or an HTTP
// mailbox. Its own generations retire through ordinary NWM2 framing.
constexpr std::uint32_t app_slots = 3;
constexpr std::uint32_t control_slot = app_slots;
constexpr w::MuxLimits limits{app_slots + 1, 2048, 8192, 8, 32, 2, 1024};
constexpr auto bank_refresh = 750ms;
enum class Control { Renew, Drain };

inline std::vector<std::uint8_t> encode(Control operation) {
    nvm::ServerRequest request;
    request.method = "NVMCTL";
    request.target = operation == Control::Renew ? "/renew-anchor-bank" : "/drain";
    return w::encode_assign(request);
}

inline std::optional<Control> decode(const w::Frame& frame, const std::optional<w::MuxDeadline>& deadline) {
    if (frame.kind != w::FrameKind::Assign || deadline) return {};
    // Match the entire canonical control envelope, not just the target
    // string. Application work cannot synthesize this reserved stream.
    if (frame.body == encode(Control::Renew)) return Control::Renew;
    if (frame.body == encode(Control::Drain)) return Control::Drain;
    return {};
}

} // namespace neura::testing::scoped_wire
