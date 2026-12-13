#pragma once

#include "server/request_execution.hpp"
#include "server/worker_mux.hpp"
#include "nvr/format.hpp"

namespace neura::testing::worker_mux_fixture {
using namespace neura::server::worker;
using D = Direction;
using K = FrameKind;
using R = MuxResult;

inline void check(bool success, const char* message) {
    if (!success) throw std::runtime_error(message);
}

inline nvr::Image request_image() {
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

inline nvr::Image scoped_image(bool scope_cancel = false, bool scope_timer = false) {
    using namespace nvr;
    auto image = request_image();
    image.transferable_layouts.emplace();
    image.types.push_back({TypeKind::Unsigned, 64});
    const auto scheduler = [](SchedulerOp op, std::uint32_t resume, std::uint32_t result = absent,
                              std::vector<Value> args = {}, std::uint32_t target = 0) {
        Exit exit;
        exit.kind = ExitKind::Scheduler;
        exit.scheduler = op;
        exit.resume = resume;
        exit.result_slot = result;
        exit.arguments = std::move(args);
        exit.target = target;
        Block block;
        block.exits = {exit};
        return block;
    };
    const auto slot = [](std::uint32_t type, std::uint32_t number) { return Value{ValueKind::Slot, type, number}; };
    auto child = image.functions.front();
    child.parameter_count = 0;
    // Slots retain the same types and numbers as the serial fixture.
    Function root;
    root.parameter_count = 1;
    root.frame_types = {3, 5, 5, 1, 1};
    root.result_type = 1;
    root.blocks = {
        scheduler(SchedulerOp::ScopeEnter, 1),
        scheduler(SchedulerOp::Spawn, 2, 1, {}, 1),
        scheduler(SchedulerOp::Spawn, 3, 2, {}, 1),
        scheduler(SchedulerOp::Join, 4, 3, {slot(5, 1)}),
        scheduler(SchedulerOp::Join, 5, 4, {slot(5, 2)}),
        scheduler(SchedulerOp::ScopeExit, 6),
    };
    Exit total;
    total.kind = ExitKind::Return;
    total.arguments = {{ValueKind::Lanes, 1, 0}};
    // Pack each child result's low byte in a different part of int32.
    Graph pack{64, {{Activation::Identity, 0, {}}}, {}};
    for (unsigned i = 0; i < 8; ++i) pack.outputs.push_back(i);
    for (unsigned i = 0; i < 8; ++i) pack.outputs.push_back(32 + i);
    for (unsigned i = 0; i < 16; ++i) pack.outputs.push_back(64);
    image.graphs.push_back(std::move(pack));
    Block sum;
    sum.graph = 1;
    sum.inputs = {slot(1, 3), slot(1, 4)};
    sum.exits = {total};
    root.blocks.push_back(sum);
    if (scope_cancel || scope_timer) {
        root.frame_types.push_back(5);
        root.blocks[0].exits[0].result_slot = 5;
        root.blocks[2].exits[0].resume = 7;
    }
    if (scope_timer) {
        image.types.push_back({TypeKind::Signed, 64});
        image.constants.push_back({6, {55, 0, 0, 0, 0, 0, 0, 0}});
        root.blocks.push_back(scheduler(SchedulerOp::ScopeSetDeadline, 3, absent,
                                        {slot(5, 5), {ValueKind::Constant, 6, 0}}));
    }
    if (scope_cancel) {
        root.frame_types.push_back(4);
        Block trigger = child.blocks[0];
        trigger.exits[0].result_slot = 3;
        trigger.exits[0].resume = 8;
        trigger.exits[0].error_slot = 6;
        trigger.exits[0].error_resume = 9;
        root.blocks.push_back(trigger);
        root.blocks.push_back(scheduler(SchedulerOp::ScopeCancel, 3, absent, {slot(5, 5)}));
        root.blocks.push_back(child.blocks[2]);
        image.constants.push_back({1, {0, 0, 0, 0}});
        child.blocks[2].exits[0].kind = ExitKind::Return;
        child.blocks[2].exits[0].arguments = {{ValueKind::Constant, 1, 0}};
    }
    image.functions = {root, child};
    return image;
}

inline std::vector<std::uint8_t> assign(std::string id, std::int64_t length = 0) {
    nvm::ServerRequest request;
    request.request_id = std::move(id);
    request.method = "POST";
    request.target = "/print";
    request.body_length = length;
    return encode_assign(request);
}

inline std::vector<std::uint8_t> call(std::uint32_t id, std::uint32_t result = 0, bool answer = false) {
    std::vector<std::uint8_t> bytes;
    mux::append_le(bytes, id, 4);
    mux::append_le(bytes, answer ? 0 : 1, 4);
    if (answer) mux::append_le(bytes, result, 4);
    return bytes;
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

template <class Wire>
void interleaved_execution_wires(Wire& wire) {
    constexpr auto host = D::HostToWorker, worker = D::WorkerToHost;
    using Context = server::RequestExecution;
    auto dispatcher = std::make_shared<Context::Dispatch>(2, nvm::ResourceBudget(nvm::ResourceBudget::unlimited()));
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
        check(wire.retire(key), "cleanly completed stream stayed alive");
    };
    finish(b, bound_b, 42);
    check(status_b == 42 && status_a == 0 && dispatcher->active() == 1, "Retiring B disrupted A");
    const MuxKey next_b{b.slot, b.generation + 1};
    wire.put(next_b, host, 0, K::Assign, assign("beta replacement"));
    check(wire.send(b, host, 3, K::Return, call(1, 99, true)) == R::Stale,
          "late Call reply was offered to the replacement generation");
    check(decode_assign(wire.take(next_b, host, K::Assign).body)->request_id == "beta replacement" &&
          !wire.pop(next_b, host), "late Return entered the replacement's queue");
    finish(a, bound_a, 17);
    check(status_a == 17 && !dispatcher->active(), "final request failed to clean up");
}

} // namespace neura::testing::worker_mux_fixture
