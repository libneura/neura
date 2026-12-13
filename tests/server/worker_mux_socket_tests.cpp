#include "server/worker_mux_socket.hpp"
#include "worker_mux_fixture.hpp"

#include <iostream>
#include <stdexcept>

namespace {
using namespace neura;
using namespace server::worker;
using namespace neura::testing::worker_mux_fixture;

constexpr D host = D::HostToWorker, worker = D::WorkerToHost;

struct Pair {
    std::array<int, 2> fd;

    Pair() {
        std::error_code error;
        fd = platform::socket_pair(error);
        if (error) throw std::system_error(error, "test socket pair");
    }
    ~Pair() {
        for (const auto entry : fd) if (entry >= 0) platform::close_socket(entry);
    }
    int take(std::size_t index) { return std::exchange(fd[index], -1); }
};

class SocketWire {
    Pair pair_;
public:
    WorkerMuxSocket left, right;
    SocketWire(MuxLimits limits, std::size_t buffer, std::size_t turn)
        : left(pair_.take(0), PeerRole::Host, limits, buffer, turn),
          right(pair_.take(1), PeerRole::Worker, limits, buffer, turn) {}

    WorkerMuxSocket& sender(D direction) { return direction == host ? left : right; }
    WorkerMuxSocket& receiver(D direction) { return direction == host ? right : left; }

    MuxIo pump(D direction) {
        auto& from = sender(direction);
        auto& to = receiver(direction);
        for (unsigned turn = 0; turn < 100000; ++turn) {
            const auto write = from.write_once();
            const auto read = to.read_once();
            check(write == MuxIo::Idle || write == MuxIo::Progress || write == MuxIo::Retry || write == MuxIo::WouldBlock,
                  "unexpected transmit termination");
            if (read == MuxIo::Backpressure) return read;
            check(read == MuxIo::Progress || read == MuxIo::Retry || read == MuxIo::WouldBlock, "unexpected receive termination");
            if (!from.writing() && read == MuxIo::WouldBlock) return MuxIo::Progress;
        }
        throw std::runtime_error("socket pump did not quiesce");
    }

    R send(MuxKey key, D direction, std::uint64_t sequence, K kind, std::span<const std::uint8_t> body = {}) {
        const auto result = sender(direction).queue({key, direction, sequence, kind, body});
        if (result == R::Accepted) check(pump(direction) == MuxIo::Progress, "unexpected receive backpressure");
        return result;
    }

    void put(MuxKey key, D direction, std::uint64_t sequence, K kind, std::span<const std::uint8_t> body = {}) {
        check(send(key, direction, sequence, kind, body) == R::Accepted, "failed to send staged packet");
    }

    Frame take(MuxKey key, D direction, K kind) {
        auto frame = pop(key, direction);
        check(frame && frame->kind == kind, "expected frame absent or out of order");
        return std::move(*frame);
    }

    std::optional<Frame> pop(MuxKey key, D direction) { return receiver(direction).pop(key); }
    bool retire(MuxKey key) { return left.retire(key) && right.retire(key); }
};

void partial_writes_and_coalesced_reads() {
    constexpr MuxKey key{0, 1};
    SocketWire wire({1, 90000, 90000, 16, 16, 2, 70000}, 70000, 8192);
    const int window = 4096;
    check(::setsockopt(wire.left.descriptor(), SOL_SOCKET, SO_SNDBUF, &window, sizeof(window)) == 0, "test send window");
    check(wire.right.read_once() == MuxIo::WouldBlock, "empty socket blocked or appeared readable");
    wire.put(key, host, 0, K::Assign, assign("partial", max_body_chunk_bytes));
    wire.take(key, host, K::Assign);
    std::vector<std::uint8_t> body(max_body_chunk_bytes);
    for (std::size_t i = 0; i < body.size(); ++i) body[i] = static_cast<std::uint8_t>(i);
    check(wire.left.queue({key, host, 1, K::BodyChunk, body}) == R::Accepted, "body frame refused");
    bool blocked = false;
    unsigned writes = 0;
    while (wire.left.writing()) {
        const auto result = wire.left.write_once();
        if (result == MuxIo::WouldBlock) { blocked = true; break; }
        if (result == MuxIo::Retry) continue;
        check(result == MuxIo::Progress, "partial write failed");
        ++writes;
    }
    check(writes > 0 && blocked && wire.left.writing(), "no short write and EAGAIN under socket pressure");
    check(wire.left.queue({key, host, 2, K::BodyEnd, {}}) == R::Backpressure, "queued over partly written frame");
    check(wire.pump(host) == MuxIo::Progress, "could not resume short write");
    check(wire.take(key, host, K::BodyChunk).body == body, "short write duplicated or omitted bytes");
    wire.put(key, host, 2, K::BodyEnd);
    wire.take(key, host, K::BodyEnd);
    check(!wire.pop(key, host), "short packet accepted twice");

    // Write several small packets before reading any bytes. The read path
    // must split coalesced frames and preserve each terminal event.
    const auto head = encode_head({200, {}, 1});
    const std::array<std::uint8_t, 1> response{57};
    check(wire.right.queue({key, worker, 0, K::Head, head}) == R::Accepted &&
          wire.right.write_once() == MuxIo::Progress && !wire.right.writing(), "coalesced Head send");
    check(wire.right.queue({key, worker, 1, K::BodyChunk, response}) == R::Accepted &&
          wire.right.write_once() == MuxIo::Progress, "coalesced BodyChunk send");
    check(wire.right.queue({key, worker, 2, K::BodyEnd, {}}) == R::Accepted &&
          wire.right.write_once() == MuxIo::Progress, "coalesced BodyEnd send");
    check(wire.right.queue({key, worker, 3, K::Done, {}}) == R::Accepted, "coalesced Done queue");
    check(!wire.right.retire(key), "stream retired before the terminal packet was sent");
    check(wire.right.write_once() == MuxIo::Progress, "coalesced Done send");
    check(wire.pump(worker) == MuxIo::Progress, "coalesced frames did not drain");
    wire.take(key, worker, K::Head);
    check(wire.take(key, worker, K::BodyChunk).body == std::vector<std::uint8_t>{57}, "coalesced body corrupted");
    wire.take(key, worker, K::BodyEnd);
    wire.take(key, worker, K::Done);
    check(wire.retire(key), "socket endpoints did not retire together");
}

void ingress_backpressure() {
    constexpr MuxKey key{0, 1};
    SocketWire wire({1, 1024, 1024, 1, 1, 2, 64}, 1024, 7);
    wire.put(key, host, 0, K::Assign, assign("queued", 1));
    const std::array<std::uint8_t, 1> body{71};
    check(wire.left.queue({key, host, 1, K::BodyChunk, body}) == R::Accepted, "sender admission failed");
    check(wire.pump(host) == MuxIo::Backpressure, "receive bounds not enforced");
    check(wire.right.read_once() == MuxIo::Backpressure, "staged frame consumed without credits");
    wire.take(key, host, K::Assign);
    check(wire.right.read_once() == MuxIo::Progress, "staged frame not retried locally");
    check(wire.take(key, host, K::BodyChunk).body == std::vector<std::uint8_t>{71}, "staged body lost");
    check(wire.right.read_once() == MuxIo::WouldBlock && !wire.pop(key, host), "retry duplicated frame");
    wire.put(key, host, 2, K::BodyEnd);
    wire.take(key, host, K::BodyEnd);
}

void malformed_is_connection_local() {
    constexpr MuxKey key{0, 1};
    const MuxLimits limits{1, 1024, 1024, 4, 4, 2, 64};
    Pair pair;
    WorkerMuxSocket worker_side(pair.take(1), PeerRole::Worker, limits, 256, 5);
    auto send_raw = [&](std::span<const std::uint8_t> bytes) {
        check(::send(pair.fd[0], bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL) ==
              static_cast<ssize_t>(bytes.size()), "could not send fixture packet");
    };
    send_raw(encode_mux({key, host, 0, K::Assign, assign("buffered")}));
    auto pump = [&] {
        for (unsigned i = 0; i < 100; ++i) {
            auto result = worker_side.read_once();
            if (result != MuxIo::Progress) return result;
        }
        throw std::runtime_error("invalid packet did not terminate");
    };
    check(pump() == MuxIo::WouldBlock, "valid prefix packet not queued");
    send_raw(encode_mux({key, worker, 0, K::Done, {}})); // Wrong physical source.
    check(pump() == MuxIo::Protocol && worker_side.descriptor() < 0 && !worker_side.pop(key) &&
          !worker_side.pop({key.slot, 2}) && worker_side.read_once() == MuxIo::Protocol,
          "malformed socket retained a routable frame or changed generation");

    Pair oversized;
    WorkerMuxSocket short_receiver(oversized.take(1), PeerRole::Worker, limits, 128, 128);
    auto long_frame = encode_mux({key, host, 1, K::BodyChunk, std::vector<std::uint8_t>(256)});
    const auto fixed = mux_prefix + frame_header_bytes;
    check(::send(oversized.fd[0], long_frame.data(), fixed, MSG_DONTWAIT | MSG_NOSIGNAL) ==
          static_cast<ssize_t>(fixed), "oversize prefix send");
    check(short_receiver.read_once() == MuxIo::Protocol, "oversize advertised body was awaited");

    Pair eof;
    WorkerMuxSocket truncated(eof.take(1), PeerRole::Worker, limits, 128, 128);
    check(::send(eof.fd[0], mux_magic.data(), mux_magic.size(), MSG_DONTWAIT | MSG_NOSIGNAL) ==
          static_cast<ssize_t>(mux_magic.size()), "truncated test send");
    ::shutdown(eof.fd[0], SHUT_WR);
    check(truncated.read_once() == MuxIo::Progress && truncated.read_once() == MuxIo::Protocol,
          "partial endpoint EOF was not rejected");
}

} // namespace

int main() {
    try {
        partial_writes_and_coalesced_reads();
        ingress_backpressure();
        malformed_is_connection_local();
        SocketWire fixture({2, 1024, 2048, 16, 32, 1, 16}, 1024, 7);
        interleaved_execution_wires(fixture);
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
    std::cout << "multiplexed worker socket checks passed\n";
}
