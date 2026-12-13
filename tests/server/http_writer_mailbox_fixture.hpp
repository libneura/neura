#pragma once

#include "server/http_writer_bridge.hpp"
#include "server/http_tcp.hpp"
#include "server/worker_mux_loop.hpp"

#include <atomic>
#include <charconv>
#include <netinet/in.h>
#include <poll.h>
#include <thread>

namespace neura::testing::http_writer_fixture {
using namespace neura::server;
using namespace neura::server::worker;
using namespace std::chrono_literals;

// Test-only host reactor: never stores a client socket or ResponseWriter.
// A deliberate BodyEnd gate stresses cancellation after a physical Assign
// was committed, without depending on interpreter speed or timer precision.
class Relay {
public:
    Relay(int fd, std::shared_ptr<HttpWriterMailbox> box, const MuxClock::Anchors& anchors,
          MuxLimits limits, std::optional<std::uint64_t> anchor_received = {})
        : stream_(fd, PeerRole::Host, limits, 1024, 9), box_(std::move(box)),
          anchors_(anchors), slots_(limits.slots), wake_(box_->watch()), anchor_received_(anchor_received) {}

    void run(Clock::time_point end) {
        using Io = MuxIo;
        while (Clock::now() < end) {
            box_->consume_wake();
            const auto read = stream_.read_once();
            if (end_of(read)) {
                if (read == Io::Closed && physical() == 0) return;
                throw std::runtime_error("worker connection closed with physical assignments");
            }
            if (const auto key = stream_.received()) input(*key);
            attach();
            const bool queued = output();
            const auto write = stream_.write_once();
            if (end_of(write)) throw std::runtime_error("worker transmit failed");
            for (auto& slot : slots_) {
                if (slot.key && slot.done && stream_.retire(*slot.key)) {
                    if (!box_->complete(*slot.owner, std::move(slot.reply)))
                        throw std::runtime_error("mailbox reused a physical assignment");
                    slot = Slot{slot.generation};
                    ++retired;
                }
            }
            if (queued || read == Io::Progress || write == Io::Progress || read == Io::Retry || write == Io::Retry) continue;
            pollfd wait[2]{{stream_.descriptor(), static_cast<short>(POLLIN | (stream_.writing() ? POLLOUT : 0)), 0},
                           {wake_.descriptor(), POLLIN, 0}};
            if (::poll(wait, 2, 3) < 0 && errno != EINTR) throw std::runtime_error("worker poll failed");
        }
        throw std::runtime_error("host fixture reactor exceeded its hard time limit");
    }

    // Called only after the fixture has confirmed worker process exit.
    void fail_physical() {
        for (const auto& slot : slots_) if (slot.owner) box_->complete(*slot.owner, std::nullopt);
        box_->begin_drain();
    }

    std::atomic<unsigned> assigned{0}, cancelled_held{0}, retired{0};

private:
    struct Slot {
        std::uint64_t generation = 0;
        std::optional<MuxKey> key{};
        std::optional<HttpWriterMailbox::Key> owner{};
        std::optional<MuxDeadline> grant{};
        std::vector<std::uint8_t> assign{};
        std::optional<http::BufferedResponse> reply{};
        std::uint64_t sequence = 0;
        bool held = false, cancel = false, cancel_sent = false, body_end = false, done = false;
    };

    static bool end_of(MuxIo result) {
        return result == MuxIo::Closed || result == MuxIo::Protocol || result == MuxIo::Error;
    }

    std::size_t physical() const {
        return std::ranges::count_if(slots_, [](const Slot& slot) { return slot.owner.has_value(); });
    }

    void attach() {
        for (std::uint32_t i = 0; i < slots_.size(); ++i) {
            auto& slot = slots_[i];
            if (slot.owner) continue;
            auto work = box_->take();
            if (!work) return;
            // Read the local CLOCK_MONOTONIC sample before deriving the
            // remainder from the original HTTP steady-clock deadline.
            // The sampling time and bootstrap transit are conservative.
            const auto sampled = MuxClock::now();
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                work->deadline - HttpWriterMailbox::Clock::now()).count();
            std::optional<MuxDeadline> grant;
            if (sampled && ns > 0 && static_cast<std::uint64_t>(ns) <= INT64_MAX - *sampled &&
                next_anchor_ < anchors_.size()) {
                const auto due = *sampled + static_cast<std::uint64_t>(ns);
                const auto token = anchors_[next_anchor_];
                if (anchor_received_) {
                    // Scoped fixture only: the worker's anchor sample
                    // precedes this observed complete bank receipt. Under
                    // the same-kernel elapsed-rate contract this can only
                    // make the worker deadline earlier, even after idle.
                    if (*anchor_received_ <= *sampled && due - *anchor_received_ <= MuxClock::maximum_nanos)
                        grant = MuxDeadline{due - *anchor_received_, MuxDeadline::anchor_device, token};
                } else grant = MuxClock::remaining(token, due);
            }
            if (!grant) {
                box_->complete(work->key, std::nullopt); // never committed to this process
                continue;
            }
            ++next_anchor_;
            slot.key = MuxKey{i, ++slot.generation};
            slot.owner = work->key;
            slot.grant = grant;
            slot.assign = encode_assign(work->request);
            slot.held = work->request.target.starts_with("/hold-");
        }
    }

    bool output() {
        for (auto& slot : slots_) {
            if (!slot.owner) continue;
            if (box_->take_cancellation(*slot.owner)) {
                slot.cancel = true;
                if (slot.held && slot.sequence != 0) ++cancelled_held;
            }
            if (slot.cancel && slot.sequence == 0) {
                box_->complete(*slot.owner, std::nullopt);
                slot = Slot{slot.generation - 1}; // Assign never committed locally.
                continue;
            }
            if (stream_.writing() || slot.done) continue;
            MuxResult queued = MuxResult::Backpressure;
            if (slot.sequence == 0) {
                queued = stream_.queue({*slot.key, Direction::HostToWorker, slot.sequence, FrameKind::Assign,
                                        slot.assign, slot.grant});
                if (queued == MuxResult::Accepted) ++assigned;
            } else if (slot.cancel && !slot.cancel_sent) {
                queued = stream_.queue({*slot.key, Direction::HostToWorker, slot.sequence, FrameKind::Cancel, {}});
                if (queued == MuxResult::Accepted) slot.cancel_sent = true;
            } else if (!slot.body_end && (!slot.held || slot.cancel_sent)) {
                queued = stream_.queue({*slot.key, Direction::HostToWorker, slot.sequence, FrameKind::BodyEnd, {}});
                if (queued == MuxResult::Accepted) slot.body_end = true;
            }
            if (queued == MuxResult::Accepted) {
                ++slot.sequence;
                return true;
            }
            if (queued != MuxResult::Backpressure && queued != MuxResult::Stale)
                throw std::runtime_error("host relay attempted an invalid worker write");
        }
        return false;
    }

    void input(MuxKey key) {
        if (key.slot >= slots_.size()) throw std::logic_error("invalid routed slot");
        auto& slot = slots_[key.slot];
        if (slot.key != key) throw std::logic_error("stale slot accepted by worker channel");
        auto frame = stream_.pop(key);
        if (!frame) throw std::logic_error("worker frame missing");
        switch (frame->kind) {
        case FrameKind::Head: {
            auto header = decode_head(frame->body);
            if (!header || header->body_length < 0 || header->body_length > 512)
                throw std::runtime_error("worker reply outside buffered profile");
            slot.reply.emplace();
            slot.reply->status = static_cast<int>(header->status);
            for (auto& [name, value] : header->headers) slot.reply->headers.push_back({std::move(name), std::move(value)});
            break;
        }
        case FrameKind::BodyChunk:
            if (!slot.reply || frame->body.size() > 512 - slot.reply->body.size())
                throw std::runtime_error("worker body outside buffered profile");
            slot.reply->body.append(frame->body.begin(), frame->body.end());
            break;
        case FrameKind::BodyEnd:
            break; // NWM2 controller validates length, state and sequence.
        case FrameKind::Done:
            slot.done = true;
            break;
        default:
            throw std::runtime_error("provider or streaming request forbidden in bodyless test relay");
        }
    }

    WorkerMuxSocket stream_;
    std::shared_ptr<HttpWriterMailbox> box_;
    const MuxClock::Anchors anchors_;
    std::vector<Slot> slots_;
    const nvm::ReactorWakeup::Watch wake_;
    const std::optional<std::uint64_t> anchor_received_;
    std::size_t next_anchor_ = 0;
};

class Fd {
public:
    int value;
    explicit Fd(int descriptor) : value(descriptor) {
        if (value < 0) throw std::system_error(errno, std::generic_category(), "HTTP fixture descriptor");
    }
    Fd(Fd&& old) noexcept : value(std::exchange(old.value, -1)) {}
    ~Fd() { if (value >= 0) platform::close_socket(value); }
    int take() { return std::exchange(value, -1); }
};

inline Fd listen(sockaddr_in& address) {
    Fd listener(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(listener.value, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listener.value, 8) != 0)
        throw std::system_error(errno, std::generic_category(), "bind HTTP fixture");
    socklen_t n = sizeof(address);
    if (::getsockname(listener.value, reinterpret_cast<sockaddr*>(&address), &n) != 0)
        throw std::system_error(errno, std::generic_category(), "HTTP fixture port");
    return listener;
}

template<class Serve>
Fd connect_using(const sockaddr_in& address, int listener, std::string_view target,
                 Serve serve, std::vector<std::jthread>& responders,
                 std::chrono::milliseconds request_timeout = 1200ms) {
    Fd client(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (::connect(client.value, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
        throw std::system_error(errno, std::generic_category(), "HTTP fixture client");
    Fd server(::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC));
    responders.emplace_back([socket = std::move(server), serve = std::move(serve), request_timeout]() mutable {
        http::ConnectionLimits limits;
        limits.request_timeout = request_timeout;
        const auto fd = socket.take();
        (void)http::serve_tcp_connection(fd, [&](const http::RequestHead& head, http::RequestBody&,
             http::ResponseWriter& writer, http::ConnectionClock::time_point deadline) {
            serve(head, writer, deadline, [fd] {
                // A full socket failure (tested with TCP RST) is distinct
                // from a client simply half-closing its send direction.
                pollfd entry{fd, 0, 0};
                return ::poll(&entry, 1, 0) > 0 && (entry.revents & (POLLERR | POLLHUP | POLLNVAL));
            });
        }, limits);
    });
    const std::string request = "GET " + std::string(target) + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
    if (::send(client.value, request.data(), request.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(request.size()))
        throw std::runtime_error("HTTP fixture request write failed");
    return client;
}

inline Fd connect(const sockaddr_in& address, int listener, std::string_view target,
                  const std::shared_ptr<HttpWriterMailbox>& box, std::vector<std::jthread>& responders,
                  std::chrono::milliseconds request_timeout = 1200ms) {
    return connect_using(address, listener, target, [box](const http::RequestHead& head,
                          http::ResponseWriter& writer, http::ConnectionClock::time_point deadline,
                          const std::function<bool()>& disconnected) {
        nvm::ServerRequest request;
        request.request_id = head.target;
        request.method = head.method;
        request.target = head.target;
        request.scheme = "http";
        request.peer = "127.0.0.1";
        for (const auto& field : head.headers) request.headers.emplace_back(field.name, field.value);
        serve_bodyless_mailbox(box, std::move(request), head, writer, deadline, disconnected);
    }, responders, request_timeout);
}

inline std::pair<int, std::string> reply(int fd) {
    const auto end = Clock::now() + 4s;
    std::string received;
    while (Clock::now() < end) {
        char bytes[256];
        const auto n = ::recv(fd, bytes, sizeof(bytes), MSG_DONTWAIT);
        if (n > 0) received.append(bytes, n);
        else if (n == 0 || (errno != EAGAIN && errno != EINTR && errno != EWOULDBLOCK))
            throw std::runtime_error("HTTP fixture connection closed before a complete response");
        const auto split = received.find("\r\n\r\n");
        const auto length = received.find("Content-Length: ");
        if (split != std::string::npos && length != std::string::npos) {
            std::size_t size{};
            const auto start = received.data() + length + std::string_view("Content-Length: ").size();
            const auto parsed = std::from_chars(start, received.data() + split, size);
            if (parsed.ec != std::errc{} || size > 512) throw std::runtime_error("invalid HTTP fixture body length");
            if (received.size() < split + 4 + size) continue;
            int status = 0;
            if (!received.starts_with("HTTP/1.") || received.size() != split + 4 + size ||
                std::from_chars(received.data() + 9, received.data() + 12, status).ec != std::errc{})
                throw std::runtime_error("malformed or duplicated HTTP response");
            if (status == 200 && received.find("Content-Type: text/plain; charset=utf-8\r\n") == std::string::npos)
                throw std::runtime_error("SDK App response header changed over the live HTTP bridge");
            return {status, received.substr(split + 4)};
        }
        pollfd wake{fd, POLLIN, 0};
        (void)::poll(&wake, 1, 10);
    }
    throw std::runtime_error("HTTP fixture reply timed out");
}

} // namespace neura::testing::http_writer_fixture
