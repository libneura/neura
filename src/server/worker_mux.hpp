#pragma once

#include "server/worker_messages.hpp"

#include <algorithm>
#include <array>
#include <deque>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace neura::server::worker {

// Internal packet format. No v1 Channel can enter this mode by inspecting
// bytes on a live connection. The embedding transport must explicitly
// select and authenticate the protocol/worker identity before use.
struct MuxKey {
    std::uint32_t slot;
    std::uint64_t generation;
    bool operator==(const MuxKey&) const = default;
};

struct MuxDeadline {
    static constexpr std::uint64_t anchor_device = UINT64_MAX;
    std::uint64_t bound_ns; // Absolute same-namespace stamp, or host remaining budget for an anchor.
    std::uint64_t time_device;
    std::uint64_t time_inode;
    bool operator==(const MuxDeadline&) const = default;
    bool anchored() const { return time_device == anchor_device; }
    bool shaped() const { return time_inode != 0 && bound_ns != 0; }
};

struct MuxPacket {
    MuxKey key;
    Direction direction;
    std::uint64_t sequence;
    FrameKind kind;
    std::span<const std::uint8_t> body;
    std::optional<MuxDeadline> deadline{}; // NWM2 Assign only, separate from SDK wall-clock metadata.
};

inline constexpr std::array<std::uint8_t, 4> mux_magic{'N', 'W', 'M', '2'};
inline constexpr std::size_t mux_prefix = 4 + 1 + 4 + 8 + 8 + 8 + 8 + 8;

namespace mux {
inline void append_le(std::vector<std::uint8_t>& out, std::uint64_t value, unsigned length) {
    for (unsigned i = 0; i < length; ++i) out.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
}

inline std::uint64_t read_le(std::span<const std::uint8_t> bytes) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < bytes.size(); ++i) value |= std::uint64_t{bytes[i]} << (i * 8);
    return value;
}
} // namespace mux

// Pack exactly one validated inner frame, keeping the preview codec separate
// from the current deployed worker protocol. Empty means non-encodable.
inline std::vector<std::uint8_t> encode_mux(const MuxPacket& packet, FrameLimits limits = {}) {
    if (!packet.key.generation || packet.kind == FrameKind::Hello ||
        (packet.deadline && (packet.kind != FrameKind::Assign || !packet.deadline->shaped())) ||
        (packet.direction != Direction::HostToWorker && packet.direction != Direction::WorkerToHost)) return {};
    const auto header = encode_header(packet.direction, {packet.kind, packet.body.size()}, limits);
    if (header.error != FrameError::None) return {};
    std::vector<std::uint8_t> bytes;
    bytes.reserve(mux_prefix + frame_header_bytes + packet.body.size());
    bytes.insert(bytes.end(), mux_magic.begin(), mux_magic.end());
    bytes.push_back(packet.direction == Direction::HostToWorker ? 1 : 2);
    mux::append_le(bytes, packet.key.slot, 4);
    mux::append_le(bytes, packet.key.generation, 8);
    mux::append_le(bytes, packet.sequence, 8);
    mux::append_le(bytes, packet.deadline ? packet.deadline->bound_ns : 0, 8);
    mux::append_le(bytes, packet.deadline ? packet.deadline->time_device : 0, 8);
    mux::append_le(bytes, packet.deadline ? packet.deadline->time_inode : 0, 8);
    bytes.insert(bytes.end(), header.bytes.begin(), header.bytes.end());
    bytes.insert(bytes.end(), packet.body.begin(), packet.body.end());
    return bytes;
}

struct MuxHeader {
    MuxKey key;
    std::uint64_t sequence;
    FrameHeader inner;
    std::optional<MuxDeadline> deadline;
};

// Inspect only the fixed prefix and inner header, before allocating or
// collecting an untrusted body. Sender/receiver never infer direction.
inline std::optional<MuxHeader> inspect_mux_header(std::span<const std::uint8_t> input, Direction physical,
                                                  FrameLimits limits = {}) {
    if (input.size() < mux_prefix + frame_header_bytes ||
        !std::equal(mux_magic.begin(), mux_magic.end(), input.begin())) return std::nullopt;
    if (physical != Direction::HostToWorker && physical != Direction::WorkerToHost) return std::nullopt;
    if (input[4] != (physical == Direction::HostToWorker ? 1 : 2)) return std::nullopt;
    const auto generation = mux::read_le(input.subspan(9, 8));
    if (!generation) return std::nullopt;
    FrameDecoder decoder(physical, limits);
    if (decoder.consume(input.subspan(mux_prefix, frame_header_bytes)).event != FrameEvent::HeaderReady)
        return std::nullopt;
    const auto header = decoder.header();
    if (header.kind == FrameKind::Hello) return std::nullopt;
    std::optional<MuxDeadline> deadline;
    const auto due = mux::read_le(input.subspan(25, 8));
    const auto device = mux::read_le(input.subspan(33, 8));
    const auto inode = mux::read_le(input.subspan(41, 8));
    if (due || device || inode) {
        deadline = MuxDeadline{due, device, inode};
        if (header.kind != FrameKind::Assign || !deadline->shaped()) return std::nullopt;
    }
    return MuxHeader{{static_cast<std::uint32_t>(mux::read_le(input.subspan(5, 4))), generation},
                     mux::read_le(input.subspan(17, 8)), header, deadline};
}

inline std::optional<MuxPacket> decode_mux(std::span<const std::uint8_t> input, Direction physical,
                                          FrameLimits limits = {}) {
    const auto header = inspect_mux_header(input, physical, limits);
    if (!header || header->inner.body_bytes != input.size() - mux_prefix - frame_header_bytes) return std::nullopt;
    return MuxPacket{header->key, physical, header->sequence, header->inner.kind,
                     input.subspan(mux_prefix + frame_header_bytes), header->deadline};
}

enum class MuxResult { Accepted, Backpressure, Stale, Protocol };

struct MuxLimits {
    std::uint32_t slots;
    std::size_t stream_bytes;
    std::size_t channel_bytes;
    std::size_t stream_frames;
    std::size_t channel_frames;
    std::size_t stream_calls;
    std::uint64_t body_bytes;
    FrameLimits frame{};
};

// Single-controller protocol and bounded queues. For a duplex socket use a
// different instance at each endpoint; observe complete sends/receives
// in that endpoint's order. This is not a socket reactor or a sandbox.
class WorkerMux {
public:
    explicit WorkerMux(MuxLimits limits) : limits_(validate(limits)), streams_(limits.slots) {}
    WorkerMux(const WorkerMux&) = delete;
    WorkerMux& operator=(const WorkerMux&) = delete;

    [[nodiscard]] MuxResult accept(std::span<const std::uint8_t> wire, Direction physical) {
        const auto decoded = decode_mux(wire, physical, limits_.frame);
        if (!decoded || decoded->key.slot >= streams_.size()) return MuxResult::Protocol;
        const auto& packet = *decoded;
        auto& stream = streams_[packet.key.slot];
        if (packet.key.generation < stream.generation || (!stream.live && packet.key.generation == stream.generation))
            return MuxResult::Stale;
        const bool assigning = !stream.live;
        if ((assigning && (packet.kind != FrameKind::Assign || stream.generation == UINT64_MAX ||
                           packet.key.generation != stream.generation + 1)) ||
            (!assigning && (packet.kind == FrameKind::Assign || packet.key.generation != stream.generation)))
            return MuxResult::Protocol;
        auto& flow = stream.flows[index(physical)];
        if (packet.sequence != flow.sequence || flow.sequence == UINT64_MAX) return MuxResult::Protocol;
        // An advisory cancel sent before the host receives Done can reach
        // the worker after it publishes Done. Do not reopen that execution.
        if (stream.done) return packet.kind == FrameKind::Cancel && packet.body.empty()
                                  ? MuxResult::Stale : MuxResult::Protocol;

        // A packet larger than an empty queue could ever fit is invalid for
        // this profile, not retryable backpressure.
        if (wire.size() > limits_.stream_bytes || wire.size() > limits_.channel_bytes) return MuxResult::Protocol;
        if (wire.size() > limits_.stream_bytes - stream.bytes || wire.size() > limits_.channel_bytes - bytes_ ||
            stream.frames == limits_.stream_frames || frames_ == limits_.channel_frames)
            return MuxResult::Backpressure;

        const bool host = physical == Direction::HostToWorker;
        std::uint32_t call_id = 0;
        std::optional<std::uint64_t> declared;
        switch (packet.kind) {
        case FrameKind::Assign:
        case FrameKind::Head: {
            std::int64_t length;
            if (packet.kind == FrameKind::Assign) {
                const auto request = decode_assign(packet.body);
                if (!request || request->kind != nvm::ServerRequest::request) return MuxResult::Protocol;
                length = request->body_length;
            } else {
                const auto head = decode_head(packet.body);
                if (stream.response_head || !head || head->status < 200 || head->status > 599) return MuxResult::Protocol;
                length = head->body_length;
            }
            if (length < -1 || (length >= 0 && std::uint64_t(length) > limits_.body_bytes)) return MuxResult::Protocol;
            if (length >= 0) declared = std::uint64_t(length);
            break;
        }
        case FrameKind::BodyChunk:
        case FrameKind::BodyEnd:
            if (host ? stream.request_end : (!stream.response_head || stream.response_end)) return MuxResult::Protocol;
            if (packet.kind == FrameKind::BodyEnd && flow.declared && flow.body_bytes != *flow.declared)
                return MuxResult::Protocol;
            if (packet.body.size() > flow.declared.value_or(limits_.body_bytes) - flow.body_bytes)
                return MuxResult::Protocol;
            break;
        case FrameKind::Call:
        case FrameKind::Return:
            if (packet.body.size() < 8) return MuxResult::Protocol;
            call_id = static_cast<std::uint32_t>(mux::read_le(packet.body.first(4)));
            if (packet.kind == FrameKind::Call) {
                if (stream.calls.size() == limits_.stream_calls || call_id <= stream.last_call) return MuxResult::Protocol;
            } else if (std::find(stream.calls.begin(), stream.calls.end(), call_id) == stream.calls.end()) {
                return MuxResult::Protocol;
            }
            break;
        case FrameKind::Cancel:
            if (stream.cancelled || !packet.body.empty()) return MuxResult::Protocol;
            break;
        case FrameKind::Done:
            if (!stream.request_end || !stream.response_end || !stream.calls.empty()) return MuxResult::Protocol;
            break;
        case FrameKind::Hello:
            return MuxResult::Protocol;
        }

        // Complete allocating steps before publishing protocol state.
        // These queues own their copies. Transport and already consumed
        // payloads need separate resource accounting.
        if (packet.kind == FrameKind::Call && stream.calls.capacity() == stream.calls.size())
            stream.calls.reserve(stream.calls.size() + 1);
        flow.queue.push_back(Frame{packet.kind, {packet.body.begin(), packet.body.end()}});
        switch (packet.kind) {
        case FrameKind::Assign:
            stream.live = true;
            stream.generation = packet.key.generation;
            flow.declared = declared;
            break;
        case FrameKind::Head: stream.response_head = true; flow.declared = declared; break;
        case FrameKind::BodyChunk: flow.body_bytes += packet.body.size(); break;
        case FrameKind::BodyEnd: (host ? stream.request_end : stream.response_end) = true; break;
        case FrameKind::Call: stream.calls.push_back(call_id); stream.last_call = call_id; break;
        case FrameKind::Return: std::erase(stream.calls, call_id); break;
        case FrameKind::Cancel: stream.cancelled = true; break;
        case FrameKind::Done: stream.done = true; break;
        default: break;
        }
        ++flow.sequence;
        stream.bytes += wire.size();
        bytes_ += wire.size();
        ++stream.frames;
        ++frames_;
        return MuxResult::Accepted;
    }

    std::optional<Frame> pop(MuxKey key, Direction direction) {
        auto* stream = find(key);
        if (!stream) return std::nullopt;
        auto& queue = stream->flows[index(direction)].queue;
        if (queue.empty()) return std::nullopt;
        Frame frame = std::move(queue.front());
        const auto bytes = mux_prefix + frame_header_bytes + frame.body.size();
        stream->bytes -= bytes;
        bytes_ -= bytes;
        --stream->frames;
        --frames_;
        queue.pop_front();
        return frame;
    }

    // Call only after external wire/VM-visible cleanup has completed.
    // Cancel is not cleanup and cannot free a still-active generation.
    bool retire(MuxKey key) {
        auto* stream = find(key);
        if (!stream || !stream->done || stream->frames != 0) return false;
        auto cleared = Stream{};
        cleared.generation = stream->generation;
        *stream = std::move(cleared);
        return true;
    }

private:
    struct Flow {
        std::uint64_t sequence = 0;
        std::uint64_t body_bytes = 0;
        std::optional<std::uint64_t> declared;
        std::deque<Frame> queue;
    };

    struct Stream {
        std::uint64_t generation = 0;
        bool live = false, request_end = false, response_head = false, response_end = false, cancelled = false, done = false;
        std::uint32_t last_call = 0;
        std::size_t bytes = 0, frames = 0;
        std::array<Flow, 2> flows;
        std::vector<std::uint32_t> calls;
    };

    static MuxLimits validate(MuxLimits limits) {
        if (!limits.slots || !limits.stream_frames || !limits.channel_frames || !limits.stream_calls ||
            limits.stream_bytes < mux_prefix + frame_header_bytes || limits.channel_bytes < mux_prefix + frame_header_bytes)
            throw std::invalid_argument("invalid multiplexed worker limits");
        return limits;
    }

    static std::size_t index(Direction direction) { return direction == Direction::HostToWorker ? 0 : 1; }

    Stream* find(MuxKey key) {
        if (key.slot >= streams_.size()) return nullptr;
        auto& stream = streams_[key.slot];
        return stream.live && stream.generation == key.generation ? &stream : nullptr;
    }

    const MuxLimits limits_;
    std::vector<Stream> streams_;
    std::size_t bytes_ = 0, frames_ = 0;
};

} // namespace neura::server::worker
