#include "server/worker_mux.hpp"
#include "worker_mux_fixture.hpp"

#include <iostream>
#include <stdexcept>

namespace {
using namespace neura;
using namespace server::worker;
using D = Direction;
using K = FrameKind;
using R = MuxResult;
using neura::testing::worker_mux_fixture::assign;

void check(bool success, const char* message) {
    if (!success) throw std::runtime_error(message);
}

struct Wire {
    WorkerMux queue;

    MuxResult send(MuxKey key, D direction, std::uint64_t sequence, K kind, std::span<const std::uint8_t> body = {}) {
        auto bytes = encode_mux({key, direction, sequence, kind, body});
        check(!bytes.empty(), "unencodable test packet");
        return queue.accept(bytes, direction);
    }

    void put(MuxKey key, D direction, std::uint64_t sequence, K kind, std::span<const std::uint8_t> body = {}) {
        check(send(key, direction, sequence, kind, body) == R::Accepted, "complete packet refused");
    }

    bool retire(MuxKey key) { return queue.retire(key); }
    std::optional<Frame> pop(MuxKey key, D direction) { return queue.pop(key, direction); }

    Frame take(MuxKey key, D direction, K kind) {
        auto frame = queue.pop(key, direction);
        check(frame && frame->kind == kind, "per-direction FIFO lost frame");
        return std::move(*frame);
    }
};

void budgets_and_identity() {
    constexpr auto host = D::HostToWorker, worker = D::WorkerToHost;
    // A slow stream is capped independently; aggregate backlog is capped too.
    Wire wire{WorkerMux({2, 250, 340, 2, 3, 1, 4})};
    const MuxKey a{0, 1}, b{1, 1}, next_a{0, 2};
    wire.put(a, host, 0, K::Assign, assign("a", 2));
    wire.put(a, host, 1, K::BodyChunk, std::array<std::uint8_t, 1>{21});
    check(wire.send(a, host, 2, K::BodyChunk, std::array<std::uint8_t, 1>{22}) == R::Backpressure,
          "slow stream exceeded queued frame cap");
    wire.put(b, host, 0, K::Assign, assign("b"));
    check(wire.send(b, host, 1, K::BodyEnd) == R::Backpressure, "aggregate queue unbounded");
    wire.take(a, host, K::Assign);
    wire.put(b, host, 1, K::BodyEnd);
    wire.take(b, host, K::Assign);
    wire.take(b, host, K::BodyEnd);
    check(wire.send(a, host, 3, K::BodyEnd) == R::Protocol, "out of order frame admitted");
    check(wire.send(a, host, 2, K::BodyEnd) == R::Protocol, "truncated body accepted");
    wire.put(a, host, 2, K::BodyChunk, std::array<std::uint8_t, 1>{22});
    check(wire.take(a, host, K::BodyChunk).body == std::vector<std::uint8_t>{21} &&
          wire.take(a, host, K::BodyChunk).body == std::vector<std::uint8_t>{22}, "stream body reversed");
    check(wire.send(a, host, 3, K::BodyChunk, std::array<std::uint8_t, 1>{23}) == R::Protocol,
          "declared body bound exceeded");
    wire.put(a, host, 3, K::BodyEnd);
    wire.take(a, host, K::BodyEnd);
    wire.put(a, host, 4, K::Cancel);
    wire.take(a, host, K::Cancel);
    check(!wire.queue.retire(a) && wire.send(next_a, host, 0, K::Assign, assign("next")) == R::Protocol,
          "advisory cancel freed a live slot");
    wire.put(a, worker, 0, K::Head, encode_head({200, {}, 0}));
    wire.put(a, worker, 1, K::BodyEnd);
    wire.take(a, worker, K::Head);
    wire.put(a, worker, 2, K::Done);
    check(!wire.queue.retire(a), "retirement discarded queued terminal frames");
    wire.take(a, worker, K::BodyEnd);
    wire.take(a, worker, K::Done);
    check(wire.queue.retire(a), "terminal stream could not retire");
    wire.put(next_a, host, 0, K::Assign, assign("next"));
    check(wire.send(a, host, 5, K::Cancel) == R::Stale && !wire.queue.pop(a, host),
          "old generation routed into new stream");

    auto truncated = encode_mux({b, worker, 0, K::Head, encode_head({200, {}, 0})});
    truncated.pop_back();
    check(wire.queue.accept(truncated, worker) == R::Protocol, "truncated inner frame accepted");
    auto marked = encode_mux({b, worker, 0, K::Head, encode_head({200, {}, 0})});
    check(wire.queue.accept(marked, host) == R::Protocol, "wire direction was not checked");
    check(wire.queue.accept(std::span(marked).subspan(mux_prefix), worker) == R::Protocol,
          "identityless legacy frame admitted into mux");
    wire.put(b, worker, 0, K::Head, encode_head({200, {}, 0}));
}

void byte_credits_and_crossed_cancel() {
    constexpr auto host = D::HostToWorker, worker = D::WorkerToHost;
    constexpr MuxKey a{0, 1}, b{1, 1};
    const auto head = assign("a", -1);
    const auto room = mux_prefix + 2 * frame_header_bytes + head.size() + mux_prefix;
    const std::array<std::uint8_t, 8> chunk{};
    // Exact accounting includes framing overhead; no retry burns sequence.
    Wire bounded{WorkerMux({2, room, room, 10, 20, 2, 64})};
    bounded.put(a, host, 0, K::Assign, head);
    check(bounded.send(a, host, 1, K::BodyChunk, chunk) == R::Backpressure, "stream bytes exceeded cap");
    check(bounded.send(b, host, 0, K::Assign, head) == R::Backpressure, "channel bytes exceeded cap");
    bounded.take(a, host, K::Assign);
    bounded.put(a, host, 1, K::BodyChunk, chunk);
    check(bounded.take(a, host, K::BodyChunk).body.size() == chunk.size(), "retry lost body");
    bounded.put(b, host, 0, K::Assign, head);

    // Mirrors the two endpoint orders. The host sent Cancel without yet
    // receiving Done; the worker had already finished, so ignores it.
    const MuxLimits limits{1, 1024, 1024, 16, 16, 2, 64};
    Wire left{WorkerMux(limits)}, right{WorkerMux(limits)};
    for (auto* peer : {&left, &right}) {
        peer->put(a, host, 0, K::Assign, assign("a"));
        peer->put(a, host, 1, K::BodyEnd);
        peer->take(a, host, K::Assign);
        peer->take(a, host, K::BodyEnd);
    }
    right.put(a, worker, 0, K::Head, encode_head({200, {}, 0}));
    right.put(a, worker, 1, K::BodyEnd);
    right.put(a, worker, 2, K::Done);
    left.put(a, host, 2, K::Cancel);
    check(right.send(a, host, 2, K::Cancel) == R::Stale, "crossed terminal cancel reopened worker state");
    for (std::uint64_t sequence = 0; sequence < 3; ++sequence) {
        const auto kind = sequence == 0 ? K::Head : sequence == 1 ? K::BodyEnd : K::Done;
        const auto frame = right.take(a, worker, kind);
        left.put(a, worker, sequence, frame.kind, frame.body);
        left.take(a, worker, kind);
    }
    left.take(a, host, K::Cancel);
    check(left.queue.retire(a) && right.queue.retire(a), "crossed cancel blocked deterministic retirement");
}


} // namespace

int main() {
    try {
        budgets_and_identity();
        byte_credits_and_crossed_cancel();
        Wire wire{WorkerMux({2, 1024, 2048, 16, 32, 1, 16})};
        neura::testing::worker_mux_fixture::interleaved_execution_wires(wire);
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
    std::cout << "multiplexed worker codec checks passed\n";
}
