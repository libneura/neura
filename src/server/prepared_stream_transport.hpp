#pragma once

#ifdef __linux__

#include "server/bodyless_app_exchange.hpp"
#include "server/http_connection.hpp"
#include "server/prepared_stream_supervisor.hpp"
#include "server/prepared_stream_credit.hpp"
#include "server/worker_mux_socket.hpp"

#include <poll.h>

namespace neura::server {

namespace detail::outbound {
using namespace std::chrono_literals;
using namespace worker;

constexpr MuxKey route{0, 1};
constexpr MuxLimits limits{1, 1024, 1024, 4, 4, 1, PreparedStreamCredit::bytes_limit};
constexpr std::string_view media = "text/plain; charset=utf-8";

class Wire {
public:
    struct Incoming {
        Frame frame;
        std::optional<MuxDeadline> deadline;
    };
    explicit Wire(int descriptor, PeerRole role)
        : socket_(descriptor, role, limits, 768, 23),
          outbound_(role == PeerRole::Host ? Direction::HostToWorker : Direction::WorkerToHost) {}

    bool send(FrameKind kind, std::vector<std::uint8_t> data, Clock::time_point until,
              std::optional<MuxDeadline> grant = {}) {
        if (Clock::now() >= until || socket_.queue({route, outbound_, sent_, kind, std::move(data), grant}) != MuxResult::Accepted)
            return false;
        ++sent_;
        while (socket_.writing() && Clock::now() < until) {
            const auto io = socket_.write_once();
            if (io == MuxIo::WouldBlock) {
                if (!wait(POLLOUT)) return false;
            } else if (io != MuxIo::Retry && io != MuxIo::Progress) return false;
        }
        return !socket_.writing();
    }

    std::optional<Incoming> read(Clock::time_point until, const std::function<bool()>& disconnected = {}) {
        while (Clock::now() < until && (!disconnected || !disconnected())) {
            const auto io = socket_.read_once();
            if (const auto received = socket_.received()) {
                if (*received != route) return {};
                auto frame = socket_.pop(*received);
                if (!frame) return {};
                return Incoming{std::move(*frame), socket_.received_deadline()};
            }
            if (io == MuxIo::WouldBlock) {
                if (!wait(POLLIN)) return {};
            } else if (io != MuxIo::Retry && io != MuxIo::Progress) return {};
        }
        return {};
    }

    int fd() const { return socket_.descriptor(); }

private:
    bool wait(short events) const {
        pollfd entry{fd(), events, 0};
        return ::poll(&entry, 1, 2) >= 0 || errno == EINTR;
    }

    WorkerMuxSocket socket_;
    Direction outbound_;
    std::uint64_t sent_ = 0;
};

template<class StreamWire>
PreparedStreamResult pump(PreparedMuxProcess& process, StreamWire& wire, const MuxClock::Anchors& anchors,
                          const http::RequestHead& head, http::ResponseWriter& writer, Clock::time_point deadline,
                          const std::function<bool()>& disconnected) {
    using Result = PreparedStreamResult;
    const auto is_disconnected = [&] { return disconnected && disconnected(); };
    const auto same_time = MuxClock::now();
    const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now()).count();
    if (!same_time || left <= 0 || static_cast<std::uint64_t>(left) > INT64_MAX - *same_time) return Result::Rejected;
    const auto grant = MuxClock::remaining(anchors.front(), *same_time + static_cast<std::uint64_t>(left));
    nvm::ServerRequest request;
    request.method = head.method;
    request.target = head.target;
    request.scheme = "http";
    request.peer = "127.0.0.1";
    for (const auto& field : head.headers) request.headers.emplace_back(field.name, field.value);
    if (!grant || head.framing != http::BodyFraming::None || head.expect_continue ||
        !BodylessAppExchange::supported(request, /*timed=*/true)) {
        if (writer.start(501, {}, 0) == http::StreamStatus::Ready) (void)writer.finish();
        return Result::Rejected;
    }
    if (!wire.send(FrameKind::Assign, encode_assign(request), deadline, grant) ||
        !wire.send(FrameKind::BodyEnd, {}, deadline)) return Result::Closed;

    PreparedStreamCredit credit;
    std::optional<std::vector<std::uint8_t>> chunk;
    bool opened = false, ended = false;
    const auto cancel = [&] {
        credit.cancel();
        (void)wire.send(FrameKind::Cancel, {}, deadline);
        return Result::Cancelled;
    };
    while (auto packet = wire.read(deadline, disconnected)) {
        if (is_disconnected()) return cancel();
        switch (packet->frame.kind) {
        case FrameKind::Head: {
            const auto decoded = decode_head(packet->frame.body);
            if (opened || !decoded || decoded->status != 200 || decoded->body_length != -1 ||
                decoded->headers != nvm::HeaderPairs{{"Content-Type", std::string(media)}})
                return Result::Rejected;
            if (writer.start(200, {{"Content-Type", std::string(media)}}, {}) != http::StreamStatus::Ready)
                return cancel();
            opened = true;
            break;
        }
        case FrameKind::BodyChunk:
            if (!opened || ended || chunk || !credit.can_offer(packet->frame.body.size())) return Result::Rejected;
            chunk = std::move(packet->frame.body);
            break;
        case FrameKind::Call: {
            const auto receipt = PreparedStreamCredit::decode(packet->frame.body);
            if (!chunk || !receipt || credit.offer(chunk->size(), receipt->vm_sequence) != receipt)
                return Result::Rejected;
            const std::string_view bytes(reinterpret_cast<const char*>(chunk->data()), chunk->size());
            if (writer.write(bytes) != http::StreamStatus::Ready) return cancel();
            if (is_disconnected() || Clock::now() >= deadline) return cancel();
            if (!wire.send(FrameKind::Return, PreparedStreamCredit::encode(*receipt, 0), deadline) ||
                !credit.acknowledge(*receipt)) return Result::Closed;
            chunk.reset();
            break;
        }
        case FrameKind::BodyEnd:
            if (!opened || chunk || !credit.finish()) return Result::Rejected;
            ended = true;
            break;
        case FrameKind::Done:
            if (!ended || !process.reap_until(deadline)) return Result::Closed;
            return writer.finish() == http::StreamStatus::Ready ? Result::Completed : Result::Cancelled;
        default: return Result::Rejected;
        }
    }
    if (is_disconnected()) return cancel();
    return Result::Closed; // Do not publish a final HTTP chunk for a failed App.
}

} // namespace detail::outbound
} // namespace neura::server
#endif // __linux__
