#include "server/worker_mux.hpp"
#include "server/request_execution.hpp"
#include "nvr/format.hpp"

#include <iostream>
#include <stdexcept>

namespace {
using namespace neura;
using namespace server::worker;
using D = Direction;
using K = FrameKind;
using R = MuxResult;

void check(bool success, const char* message) {
    if (!success) throw std::runtime_error(message);
}

nvr::Image request_image() {
    using namespace nvr;
    Image image;
    image.types = {{TypeKind::Void}, {TypeKind::Signed, 32}, {TypeKind::Text},
                   {TypeKind::Array, 0, 2}, {TypeKind::Unsigned, 32}};
    image.graphs = {Graph{}};
    image.imports = {{"neura.test.answer", 1, {}, 1, 4}};
    Exit host;
    host.kind = ExitKind::Host;
    host.target = 0;
    host.result_slot = 1;
    host.resume = 1;
    host.error_slot = 2;
    host.error_resume = 2;
    Exit result;
    result.kind = ExitKind::Return;
    result.arguments = {{ValueKind::Slot, 1, 1}};
    Exit trap;
    trap.kind = ExitKind::Trap;
    trap.reason = 3;
    Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3, 1, 4};
    entry.blocks.resize(3);
    entry.blocks[0].exits = {host};
    entry.blocks[1].exits = {result};
    entry.blocks[2].exits = {trap};
    image.functions = {entry};
    image.entry = 0;
    return load(encode(image));
}

std::vector<std::uint8_t> assign(std::string id, std::int64_t length = 0) {
    nvm::ServerRequest request;
    request.request_id = std::move(id);
    request.method = "POST";
    request.target = "/print";
    request.body_length = length;
    return encode_assign(request);
}

std::vector<std::uint8_t> call(std::uint32_t id, std::uint32_t result = 0, bool answer = false) {
    std::vector<std::uint8_t> bytes;
    mux::append_le(bytes, id, 4);
    mux::append_le(bytes, answer ? 0 : 1, 4);
    if (answer) mux::append_le(bytes, result, 4);
    return bytes;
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

struct Binding {
    std::shared_ptr<server::RequestReadiness> ready;
    std::optional<std::uint64_t> answer;
};

class ReturnBridge final : public server::AsyncRequestService {
public:
    explicit ReturnBridge(std::shared_ptr<Binding> state) : state_(std::move(state)) {}
    const nvm::HostSignature& signature() const override { return signature_; }
    Started begin_async(const nvm::HostRequest& request, std::shared_ptr<server::RequestReadiness> ready) override {
        check(request.sequence == 0, "unexpected host sequence in fixture");
        state_->ready = std::move(ready);
        nvm::PendingOperation pending;
        pending.attempt = [state = state_](bool cancel) -> std::optional<nvm::HostCompletion> {
            if (cancel || !state->answer) return std::nullopt;
            return nvm::HostCompletion::ok({*state->answer, {}, {}});
        };
        return pending;
    }
private:
    std::shared_ptr<Binding> state_;
    const nvm::HostSignature signature_{"neura.test.answer", 1, {}, {nvr::TypeKind::Signed, 32}, {nvr::TypeKind::Unsigned, 32}};
};

void interleaved_execution_wires() {
    constexpr auto host = D::HostToWorker, worker = D::WorkerToHost;
    using Context = server::RequestExecution;
    auto dispatcher = std::make_shared<Context::Dispatch>(2, nvm::ResourceBudget(nvm::ResourceBudget::unlimited()));
    Wire wire{WorkerMux({2, 1024, 2048, 16, 32, 1, 16})};
    const auto image = std::make_shared<const nvr::Image>(request_image());
    const MuxKey a{0, 1}, b{1, 1};
    auto start = [&](MuxKey key, std::string name, int& status) {
        wire.put(key, host, 0, K::Assign, assign(name));
        auto frame = wire.take(key, host, K::Assign);
        check(decode_assign(frame.body)->request_id == name, "Assign routed to another request");
        wire.put(key, host, 1, K::BodyEnd);
        wire.take(key, host, K::BodyEnd);
        auto binding = std::make_shared<Binding>();
        Context::Services services;
        services.push_back(std::make_unique<ReturnBridge>(binding));
        auto context = std::make_unique<Context>(
            image, std::span<const std::string>{}, std::move(services), Context::Limits{4, 1000, 1024},
            [&status, key, &wire](std::optional<nvm::Event> result) {
                check(result && result->kind == nvm::Event::Kind::Completed, "provider result VM trap");
                status = result->status;
                wire.put(key, worker, 1, K::Head, encode_head({200, {}, 1}));
                wire.put(key, worker, 2, K::BodyChunk, std::array{static_cast<std::uint8_t>(status)});
                wire.put(key, worker, 3, K::BodyEnd);
                wire.put(key, worker, 4, K::Done);
            });
        check(bool(dispatcher->admit(context)), "request was not admitted");
        return binding;
    };
    int status_a = 0, status_b = 0;
    auto bound_a = start(a, "alpha", status_a);
    auto bound_b = start(b, "beta", status_b);
    auto one = [&] {
        return dispatcher->run_one([&](Context& context, auto ticket, bool cancelled) {
            return context.step(ticket, cancelled, dispatcher);
        });
    };
    check(one() && one() && !one() && bound_a->ready && bound_b->ready, "independent VMs did not park");
    wire.put(a, worker, 0, K::Call, call(1));
    wire.put(b, worker, 0, K::Call, call(1));
    check(wire.send(a, worker, 1, K::Call, call(2)) == R::Protocol, "too many provider calls");
    wire.take(a, worker, K::Call);
    wire.take(b, worker, K::Call);
    check(wire.send(b, host, 2, K::Return, call(2, 99, true)) == R::Protocol, "unknown Call id matched");
    const auto finish = [&](MuxKey key, const auto& binding, unsigned answer) {
        wire.put(key, host, 2, K::Return, call(1, answer, true));
        auto frame = wire.take(key, host, K::Return);
        binding->answer = mux::read_le(std::span(frame.body).subspan(8, 4));
        binding->ready->signal();
        check(one() && one(), "routed reply did not resume the VM");
        wire.take(key, worker, K::Head);
        check(wire.take(key, worker, K::BodyChunk).body == std::vector{static_cast<std::uint8_t>(answer)},
              "response crossed stream identity");
        wire.take(key, worker, K::BodyEnd);
        wire.take(key, worker, K::Done);
        check(wire.queue.retire(key), "cleanly completed stream stayed alive");
    };
    finish(b, bound_b, 42);
    check(status_b == 42 && status_a == 0 && dispatcher->active() == 1, "Retiring B disrupted A");
    const MuxKey next_b{b.slot, b.generation + 1};
    wire.put(next_b, host, 0, K::Assign, assign("beta replacement"));
    check(wire.send(b, host, 3, K::Return, call(1, 99, true)) == R::Stale,
          "late Call reply was offered to the replacement generation");
    check(decode_assign(wire.take(next_b, host, K::Assign).body)->request_id == "beta replacement" &&
          !wire.queue.pop(next_b, host), "late Return entered the replacement's queue");
    finish(a, bound_a, 17);
    check(status_a == 17 && !dispatcher->active(), "final request failed to clean up");
}

} // namespace

int main() {
    try {
        budgets_and_identity();
        byte_credits_and_crossed_cancel();
        interleaved_execution_wires();
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
    std::cout << "multiplexed worker codec checks passed\n";
}
