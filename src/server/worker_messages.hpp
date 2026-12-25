#pragma once

// Typed bodies of the Assign and Head frames of the request-worker protocol
// (docs/design/Backend030.md, "Request-worker protocol"), and a blocking
// channel that sends and receives checked frames over one stream socket (a
// descriptor on POSIX, an AF_UNIX Winsock socket on Windows).

#include "nvm/app_services.hpp"
#include "platform/socket.hpp"
#include "server/worker_wire.hpp"

#include <memory>
#include <chrono>
#include <optional>
#include <span>
#include <vector>

namespace neura::server::worker {

// Assign, version 1, all integers little-endian, each text a uint32 byte
// count and its bytes:
//   uint32 kind (1 request, 2 startup check), text request identifier,
//   int64 deadline (Unix nanoseconds), text peer, text scheme, text method,
//   text target, uint32 header count, that many (text name, text value),
//   int64 body length (-1 when unknown), uint32 lease count (0 in 0.3.0).
std::vector<std::uint8_t> encode_assign(const nvm::ServerRequest& request);
std::optional<nvm::ServerRequest> decode_assign(std::span<const std::uint8_t> body);

// Head, version 1: uint32 status, uint32 header count, that many
// (text name, text value), int64 body length: the exact byte count of a
// complete body, sent with Content-Length, or -1 for a body streamed with
// chunked transfer coding.
struct ResponseHead {
    std::uint32_t status = 0;
    nvm::HeaderPairs headers;
    std::int64_t body_length = -1;
};
std::vector<std::uint8_t> encode_head(const ResponseHead& head);
std::optional<ResponseHead> decode_head(std::span<const std::uint8_t> body);

struct Frame {
    FrameKind kind;
    std::vector<std::uint8_t> body;
};

using Clock = std::chrono::steady_clock;

// One endpoint of a worker channel. Every frame passes the channel's
// ChannelSequence, outgoing frames before they are written. The first
// failure ends the channel. Not thread-safe.
class Channel {
public:
    enum class Status { Ok, Closed, TimedOut, Failed };

    // Takes ownership of `descriptor`, a connected stream socket. Without
    // `nonblocking`, which says it already is, the channel makes it so.
    Channel(platform::native_socket descriptor, PeerRole role, WorkerIdentity expected, bool nonblocking = false);
    ~Channel();
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;

    Status send(FrameKind kind, std::span<const std::uint8_t> body, Clock::time_point deadline);
    // Coalesces Head, optional BodyChunk (when non-empty and <= max_body_chunk_bytes),
    // BodyEnd, and Done into a single wire write after checking each frame against
    // the channel's state machine.
    Status send_complete_response(std::span<const std::uint8_t> head, std::span<const std::uint8_t> body,
                                  Clock::time_point deadline);
    // Assign and the BodyEnd of a request without a body, in one write.
    // `assigned` says that the whole Assign frame was written, whatever
    // became of the rest: the worker may then run the request.
    Status send_without_body(std::span<const std::uint8_t> assign, Clock::time_point deadline, bool& assigned);
    // The next complete frame; on any other status, nothing.
    std::optional<Frame> receive(Clock::time_point deadline);
    // The next frame if it is complete without waiting; nothing otherwise,
    // and the status changes only when the channel ended or failed.
    std::optional<Frame> receive_ready();
    Status status() const { return status_; }
    ProtocolFailure failure() const { return sequence_.failure(); }
    const ChannelSequence& sequence() const { return sequence_; }
    platform::native_socket descriptor() const { return descriptor_; }

    // Sends this side's Hello and checks the peer's.
    Status greet(const Hello& hello, Clock::time_point deadline);
    // The two halves of greet. The host sends its Hello before a process
    // has the other end, so that the new worker finds it and does not wait.
    Status send_hello(const Hello& hello, Clock::time_point deadline);
    Status receive_hello(Clock::time_point deadline);
    // Begin an independent channel sequence only after a completed request.
    // The worker acknowledges the host's greeting after destroying its VM.
    Status renew(const Hello& hello, Clock::time_point deadline);

    // While a send waits for the peer to read, read what the peer sends into
    // the receive buffer, so two endpoints that both send cannot block each
    // other. The worker sets it: what it buffers is bounded by the request
    // body the host sends (S-6).
    void read_while_sending(bool enabled) { read_while_sending_ = enabled; }

private:
    static constexpr std::size_t receive_bytes = 64 * 1024;

    bool append_frame(std::vector<std::uint8_t>& wire, FrameKind kind, std::span<const std::uint8_t> payload);
    Status write_all(std::span<const std::uint8_t> wire, Clock::time_point deadline, std::size_t* taken = nullptr);
    // Receives what is there into buffer_; the result of recv(2).
    long receive_more();
    Status fill(Clock::time_point deadline, bool wait = true);
    std::optional<Frame> receive(Clock::time_point deadline, bool wait);

    platform::native_socket descriptor_;
    PeerRole role_;
    ChannelSequence sequence_;
    FrameDecoder decoder_;
    std::vector<std::uint8_t> buffer_;
    std::unique_ptr<std::uint8_t[]> scratch_;
    std::size_t offset_ = 0;
    Status status_ = Status::Ok;
    bool read_while_sending_ = false;
    Frame partial_{FrameKind::Hello, {}};
    bool peer_closed_ = false;
};

// The provider map both sides of a server channel expect.
WorkerIdentity server_identity(const ImageDigest& image);

} // namespace neura::server::worker
