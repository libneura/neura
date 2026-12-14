#pragma once

#ifdef __linux__

#include "server/worker_mux.hpp"

#include <cerrno>
#include <sys/socket.h>

namespace neura::server::worker {

enum class MuxIo { Progress, Retry, WouldBlock, Backpressure, Idle, Closed, Protocol, Error };

// A bounded connected Linux stream adapter. The caller authenticates the
// channel and selects NWM2 explicitly. It owns epoll/poll interest, read
// and write scheduling, and cancellation of executions when a socket ends.
// All adapter methods are called by a single controller.
class WorkerMuxSocket {
public:
    // Takes ownership of the descriptor, including on configuration failure.
    WorkerMuxSocket(int descriptor, PeerRole local, MuxLimits limits, std::size_t packet_bytes,
                    std::size_t bytes_per_pump)
        : fd_(descriptor), local_(local), frame_(limits.frame), frame_bytes_(packet_bytes),
          pump_bytes_(bytes_per_pump), mux_(std::in_place, limits), reader_(checked_size()) {
        if (!platform::set_no_inherit(fd_.value))
            throw std::runtime_error("multiplexed worker socket must be close-on-exec");
    }
    WorkerMuxSocket(const WorkerMuxSocket&) = delete;
    WorkerMuxSocket& operator=(const WorkerMuxSocket&) = delete;

    int descriptor() const { return fd_.value; }
    bool writing() const { return !writer_.empty(); }

    // The owner has elected to discard this entire connection. Never
    // mistake a partial queued frame for successful peer delivery.
    void discard_connection() {
        received_.reset();
        received_deadline_.reset();
        incoming_deadline_.reset();
        (void)terminate(MuxIo::Closed);
    }
    // Identity delivered by the last read_once; stale and failed calls clear it.
    std::optional<MuxKey> received() const { return received_; }
    std::optional<MuxDeadline> received_deadline() const { return received_deadline_; }

    // Admit before any bytes are put on the socket; the local sequencer
    // observes this frame once. An unsuccessful retry commits nothing.
    MuxResult queue(const MuxPacket& packet) {
        if (!mux_ || packet.direction != outbound() || packet.body.size() > frame_bytes_ - fixed)
            return MuxResult::Protocol;
        if (writing()) return MuxResult::Backpressure;
        auto wire = encode_mux(packet, frame_);
        if (wire.empty()) return MuxResult::Protocol;
        const auto result = mux_->accept(wire, outbound());
        if (result != MuxResult::Accepted) return result;
        // Only this adapter observes outgoing packets; it removes each
        // from the controller immediately and retains its encoded bytes.
        if (!mux_->pop(packet.key, outbound())) {
            terminate(MuxIo::Error);
            return MuxResult::Protocol;
        }
        writer_ = std::move(wire);
        transmitting_ = packet.key;
        return MuxResult::Accepted;
    }

    // At most one system call per pump, including under EINTR. Never requeue
    // a packet after a short write. MSG_NOSIGNAL keeps EPIPE process-local.
    MuxIo write_once() {
        if (!mux_) return end_;
        if (!writing()) return MuxIo::Idle;
        const auto count = ::send(fd_.value, writer_.data() + sent_,
                                  std::min(writer_.size() - sent_, pump_bytes_), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (count < 0) return io_failure();
        if (count == 0) return terminate(MuxIo::Error);
        sent_ += static_cast<std::size_t>(count);
        if (sent_ == writer_.size()) {
            std::vector<std::uint8_t>{}.swap(writer_);
            transmitting_.reset();
            sent_ = 0;
        }
        return MuxIo::Progress;
    }

    // Leave coalesced following packets in the socket until this frame is
    // dispatched. One completed, backpressured packet remains parked here
    // unchanged until the application drains controller credits.
    MuxIo read_once() {
        received_.reset();
        received_deadline_.reset();
        if (!mux_) return end_;
        if (used_ == need_) return commit_inbound();
        const auto count = ::recv(fd_.value, reader_.data() + used_, std::min(need_ - used_, pump_bytes_), MSG_DONTWAIT);
        if (count < 0) return io_failure();
        if (count == 0) return terminate(used_ ? MuxIo::Protocol : MuxIo::Closed);
        used_ += static_cast<std::size_t>(count);
        if (used_ == fixed && need_ == fixed) {
            const auto header = inspect_mux_header(std::span(reader_).first(fixed), inbound(), frame_);
            if (!header || header->inner.body_bytes > frame_bytes_ - fixed) return terminate(MuxIo::Protocol);
            need_ += header->inner.body_bytes;
            incoming_ = header->key;
            incoming_deadline_ = header->deadline;
        }
        return used_ == need_ ? commit_inbound() : MuxIo::Progress;
    }

    std::optional<Frame> pop(MuxKey key) {
        return mux_ ? mux_->pop(key, inbound()) : std::nullopt;
    }

    bool retire(MuxKey key) {
        // Do not permit local retirement when a terminal control frame
        // could still be buffered for the transport on this generation.
        return mux_ && transmitting_ != key && mux_->retire(key);
    }

private:
    static constexpr std::size_t fixed = mux_prefix + frame_header_bytes;

    struct Owned {
        int value;
        ~Owned() { close(); }
        void close() {
            if (value >= 0) platform::close_socket(std::exchange(value, -1));
        }
    };

    Direction outbound() const {
        return local_ == PeerRole::Host ? Direction::HostToWorker : Direction::WorkerToHost;
    }

    Direction inbound() const {
        return local_ == PeerRole::Host ? Direction::WorkerToHost : Direction::HostToWorker;
    }

    std::size_t checked_size() const {
        if (fd_.value < 0 || (local_ != PeerRole::Host && local_ != PeerRole::Worker) || frame_bytes_ < fixed ||
            frame_bytes_ > mux_prefix + max_frame_bytes || pump_bytes_ == 0)
            throw std::invalid_argument("invalid multiplexed worker socket limits");
        return frame_bytes_;
    }

    MuxIo commit_inbound() {
        const auto result = mux_->accept(std::span(reader_).first(used_), inbound());
        if (result == MuxResult::Protocol) return terminate(MuxIo::Protocol);
        if (result == MuxResult::Backpressure) return MuxIo::Backpressure;
        // Accepted or stale. Neither needs to re-enter the sequencer.
        if (result == MuxResult::Accepted) {
            received_ = incoming_;
            received_deadline_ = incoming_deadline_;
        }
        used_ = 0;
        need_ = fixed;
        return MuxIo::Progress;
    }

    MuxIo io_failure() {
        if (errno == EINTR) return MuxIo::Retry; // not a loss of socket readiness
        if (errno == EAGAIN || errno == EWOULDBLOCK) return MuxIo::WouldBlock;
        return terminate(MuxIo::Error);
    }

    MuxIo terminate(MuxIo reason) {
        fd_.close();
        mux_.reset();
        std::vector<std::uint8_t>{}.swap(reader_);
        std::vector<std::uint8_t>{}.swap(writer_);
        transmitting_.reset();
        end_ = reason;
        return reason;
    }

    Owned fd_;
    const PeerRole local_;
    const FrameLimits frame_;
    const std::size_t frame_bytes_, pump_bytes_;
    std::optional<WorkerMux> mux_;
    std::vector<std::uint8_t> reader_, writer_;
    std::optional<MuxKey> transmitting_, incoming_, received_;
    std::optional<MuxDeadline> incoming_deadline_, received_deadline_;
    std::size_t used_ = 0, need_ = fixed, sent_ = 0;
    MuxIo end_ = MuxIo::Closed;
};

} // namespace neura::server::worker

#endif // __linux__
