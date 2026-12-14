#pragma once

#ifdef __linux__
#include "server/prepared_scoped_wire.hpp"
#include "server/bounded_ingress_wire.hpp"
#include "server/scoped_stream_lease.hpp"
#include "server/scoped_stream_profile.hpp"

namespace neura::server::scoped_stream_wire {

using namespace worker;
using Lease = ScopedStreamLease;
inline constexpr std::uint32_t lanes = 2, control_slot = scoped_wire::control_slot;
inline constexpr MuxLimits limits{control_slot + 1, 2048, 6144, 8, 24, 1, Lease::bytes_limit};
inline constexpr std::string_view media = "text/plain; charset=utf-8";
inline constexpr std::uint32_t open_code = 0x4e535501;
inline constexpr std::uint32_t chunk_code = 0x4e535502;
inline constexpr std::uint32_t finish_code = 0x4e535503;
inline constexpr std::uint32_t admission_code = 0x4e535504;
inline constexpr std::size_t duplex_call_limit = bounded_ingress::body_limit + Lease::chunks_limit + 3;
static_assert(lanes <= scoped_wire::app_slots);
static_assert(lanes == ScopedStreamProfileV2::lanes);
static_assert(bounded_ingress::body_limit == ScopedAppRegistry::max_body);
static_assert(MuxClock::anchor_size <= limits.body_bytes);

// Distinct process authority and request-deadline grants share only
// authenticated transport framing. No absolute or wall clock crosses it.
enum class Control { RenewBank, Drain, ProbeLease, CommitLease, GrantCredit, ObserveHeadroom, EnableEscrow, ObserveEscrow };
constexpr std::uint64_t escrow_service_reserve = 1'024;
constexpr auto lease_startup = std::chrono::seconds(2);
constexpr auto lease_window = std::chrono::milliseconds(2500);
constexpr auto lease_supervisor_margin = std::chrono::milliseconds(10);
constexpr auto headroom_wait = std::chrono::milliseconds(150);
constexpr auto lease_window_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(lease_window).count();
constexpr std::uint64_t lease_device = UINT64_MAX - 1, credit_device = UINT64_MAX - 2;
constexpr std::size_t credit_bytes = 24;
constexpr std::size_t lease_probe_size = 8, headroom_bytes = 32, escrow_bytes = 72;

inline std::vector<std::uint8_t> encode_control(Control op) {
    if (op == Control::RenewBank) return scoped_wire::encode(scoped_wire::Control::Renew);
    if (op == Control::Drain) return scoped_wire::encode(scoped_wire::Control::Drain);
    nvm::ServerRequest request;
    request.method = "NVMCTL";
    request.target = op == Control::ProbeLease ? "/probe-supervisor-lease" :
        op == Control::CommitLease ? "/commit-supervisor-lease" :
        op == Control::GrantCredit ? "/grant-execution-credit" : op == Control::ObserveHeadroom ? "/observe-v3-headroom" :
        op == Control::EnableEscrow ? "/enable-v3-request-escrow" : "/observe-v3-request-escrow";
    return encode_assign(request);
}

inline std::optional<Control> decode_control(const Frame& frame, const std::optional<MuxDeadline>& grant,
                                             bool leased, bool duplex = false) {
    if (auto op = scoped_wire::decode(frame, grant))
        return *op == scoped_wire::Control::Renew ? Control::RenewBank : Control::Drain;
    if (!leased || frame.kind != FrameKind::Assign) return {};
    if (!grant && frame.body == encode_control(Control::ProbeLease)) return Control::ProbeLease;
    if (duplex && !grant && frame.body == encode_control(Control::ObserveHeadroom)) return Control::ObserveHeadroom;
    if (duplex && !grant && frame.body == encode_control(Control::ObserveEscrow)) return Control::ObserveEscrow;
    if (grant && grant->time_device == lease_device && grant->time_inode && grant->bound_ns > 0 &&
        grant->bound_ns <= lease_window_ns && frame.body == encode_control(Control::CommitLease))
        return Control::CommitLease;
    if (grant && grant->time_device == credit_device && grant->time_inode && grant->bound_ns > 0 &&
        grant->bound_ns <= nvm::Execution::max_scoped_app_credit) {
        if (frame.body == encode_control(Control::GrantCredit)) return Control::GrantCredit;
        if (duplex && frame.body == encode_control(Control::EnableEscrow)) return Control::EnableEscrow;
    }
    return {};
}

inline constexpr bool credits(Control op) { return op == Control::GrantCredit || op == Control::EnableEscrow; }

inline constexpr std::size_t control_bytes(Control op) {
    return op == Control::RenewBank ? MuxClock::anchor_size : op == Control::ProbeLease ? lease_probe_size :
           credits(op) ? credit_bytes : op == Control::ObserveHeadroom ? headroom_bytes :
           op == Control::ObserveEscrow ? escrow_bytes : 0;
}

// This control is an observation, not a grant or a promise of future
// admission. Its scope is one exact, authenticated V3 worker/lease.
struct HeadroomReceipt {
    std::uint64_t control, lease, charged, limit;
};

inline std::vector<std::uint8_t> encode_headroom(const HeadroomReceipt& receipt) {
    std::vector<std::uint8_t> payload;
    for (const auto value : {receipt.control, receipt.lease, receipt.charged, receipt.limit})
        mux::append_le(payload, value, 8);
    return payload;
}

inline std::optional<HeadroomReceipt> validate_headroom(std::span<const std::uint8_t> payload,
        std::uint64_t control, std::uint64_t lease, std::uint64_t minimum_charge) {
    if (payload.size() != headroom_bytes || !control || !lease) return {};
    const HeadroomReceipt observed{mux::read_le(payload.first(8)), mux::read_le(payload.subspan(8, 8)),
        mux::read_le(payload.subspan(16, 8)), mux::read_le(payload.subspan(24, 8))};
    if (observed.control != control || observed.lease != lease ||
        observed.limit != ScopedStreamProfileV2::lifetime_steps ||
        observed.charged < minimum_charge || observed.charged > observed.limit) return {};
    return observed;
}

inline std::vector<std::uint8_t> encode_escrow(std::uint64_t control, std::uint64_t lease,
        const nvm::Execution::ScopedAppEscrowCut& cut, std::uint64_t refused) {
    auto bytes = encode_headroom({control, lease, cut.charged, cut.hard});
    for (const auto value : {cut.window, cut.service, cut.reserved, cut.active, refused}) mux::append_le(bytes, value, 8);
    return bytes;
}

struct EscrowReceipt { nvm::Execution::ScopedAppEscrowCut cut; std::uint64_t refused; };

inline std::optional<EscrowReceipt> validate_escrow(std::span<const std::uint8_t> payload,
        std::uint64_t control, std::uint64_t lease, std::uint64_t minimum_charge) {
    if (payload.size() != escrow_bytes) return {};
    const auto common = validate_headroom(payload.first(headroom_bytes), control, lease, minimum_charge);
    if (!common) return {};
    const nvm::Execution::ScopedAppEscrowCut cut{common->charged, common->limit,
        mux::read_le(payload.subspan(32, 8)), mux::read_le(payload.subspan(40, 8)),
        mux::read_le(payload.subspan(48, 8)), mux::read_le(payload.subspan(56, 8))};
    if (cut.window > cut.hard || cut.charged > cut.window || cut.service > escrow_service_reserve ||
        cut.service > cut.window - cut.charged || cut.reserved > cut.window - cut.charged - cut.service ||
        cut.active > lanes || (!cut.active && cut.reserved)) return {};
    return EscrowReceipt{cut, mux::read_le(payload.subspan(64, 8))};
}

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

// The authenticated adapter selects a profile-specific Call bound. The
// established V2/V3 decoders below always keep their original limits.
inline std::optional<Message> decode_bounded(std::span<const std::uint8_t> input, std::uint32_t call_limit) {
    if (input.size() != 56) return {};
    const auto call = static_cast<std::uint32_t>(mux::read_le(input.first(4)));
    const auto phase = mux::read_le(input.subspan(4, 4));
    if (!call || call > call_limit ||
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

inline std::optional<Message> decode(std::span<const std::uint8_t> input, bool duplex = false) {
    return decode_bounded(input,duplex ? duplex_call_limit : Lease::chunks_limit+2);
}

struct Admission {
    std::uint32_t call;
    ScopedAppRegistry::Key request;
    ScopedAppRegistry::Origin owner;
    bool operator==(const Admission&) const = default;
};

inline std::vector<std::uint8_t> encode_admission(const Admission& marker) {
    std::vector<std::uint8_t> output;
    mux::append_le(output, marker.call, 4);
    mux::append_le(output, admission_code, 4);
    mux::append_le(output, marker.request.domain, 8);
    mux::append_le(output, marker.request.generation, 8);
    mux::append_le(output, marker.request.slot, 4);
    mux::append_le(output, marker.owner.task, 8);
    mux::append_le(output, marker.owner.scope, 8);
    return output;
}

inline std::optional<Admission> decode_admission(std::span<const std::uint8_t> input) {
    if (input.size() != 44 || mux::read_le(input.subspan(4, 4)) != admission_code) return {};
    const auto call = static_cast<std::uint32_t>(mux::read_le(input.first(4)));
    const auto domain = mux::read_le(input.subspan(8, 8)), generation = mux::read_le(input.subspan(16, 8));
    const auto slot = static_cast<std::uint32_t>(mux::read_le(input.subspan(24, 4)));
    const auto task = mux::read_le(input.subspan(28, 8)), scope = mux::read_le(input.subspan(36, 8));
    if (!call || call > duplex_call_limit || !domain || !generation || slot >= lanes || !task || !scope) return {};
    return Admission{call, {domain, generation, slot}, {task, scope}};
}

inline bool bad(MuxIo event) {
    return event == MuxIo::Closed || event == MuxIo::Error || event == MuxIo::Protocol;
}

} // namespace neura::server::scoped_stream_wire
#endif
