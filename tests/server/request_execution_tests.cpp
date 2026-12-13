#include "server/request_execution.hpp"
#include "nvr/format.hpp"

#include <atomic>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
using namespace neura;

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

// An external provider completing on another thread, not an invoke()
// masquerading as asynchronous work. Producers retain mailbox state and
// the wake handle only. The operation lease and service are request-owned.
struct Mailbox {
    std::uint64_t sequence = UINT64_MAX;
    std::shared_ptr<server::RequestReadiness> ready;
    std::atomic<unsigned> answer{0};
    std::atomic<unsigned> cancelled{0}, released{0}, provider_gone{0}, attempts{0};

    void publish(unsigned value) {
        answer.store(value);
        ready->signal();
    }
};

class Provider : public server::AsyncRequestService {
public:
    explicit Provider(std::vector<std::shared_ptr<Mailbox>> boxes, bool early = false)
        : boxes_(std::move(boxes)), early_(early) {}
    ~Provider() override {
        for (const auto& box : boxes_) ++box->provider_gone;
    }

    const nvm::HostSignature& signature() const override { return signature_; }

    Started begin_async(const nvm::HostRequest& request, std::shared_ptr<server::RequestReadiness> ready) override {
        const auto& box = boxes_.at(request.sequence);
        check(!box->ready && !box->answer, "operation reused an occupied mailbox");
        box->sequence = request.sequence;
        box->ready = std::move(ready);
        if (early_) box->publish(53);
        nvm::PendingOperation operation;
        operation.attempt = [lease = std::make_shared<Lease>(box)](bool cancel) -> std::optional<nvm::HostCompletion> {
            const auto& box = lease->box;
            ++box->attempts;
            if (cancel) {
                ++box->cancelled;
                return std::nullopt;
            }
            const auto value = box->answer.exchange(0);
            if (!value) return std::nullopt;
            return nvm::HostCompletion::ok({value, {}, {}});
        };
        return operation;
    }

private:
    struct Lease {
        explicit Lease(std::shared_ptr<Mailbox> value) : box(std::move(value)) {}
        ~Lease() { ++box->released; }
        std::shared_ptr<Mailbox> box;
    };
    std::vector<std::shared_ptr<Mailbox>> boxes_;
    bool early_;
    nvm::HostSignature signature_{"neura.test.answer", 1, {}, {nvr::TypeKind::Signed, 32}, {nvr::TypeKind::Unsigned, 32}};
};

void external_provider_runs() {
    using Context = server::RequestExecution;
    using Dispatch = Context::Dispatch;
    nvm::ResourceBudget budget(nvm::ResourceBudget::unlimited());
    auto dispatcher = std::make_shared<Dispatch>(2, budget);
    const auto image = std::make_shared<const nvr::Image>(request_image());
    const auto add = [&](std::shared_ptr<Mailbox> box, int& dumps, int& output, bool early = false) {
        Context::Services providers;
        providers.push_back(std::make_unique<Provider>(std::vector{std::move(box)}, early));
        auto request = std::make_unique<nvm::TaskDumpRequest>();
        request->requested = true;
        request->write = [&dumps](const std::string& text) {
            check(text.empty(), "serial request reported a foreign stack");
            ++dumps;
        };
        auto context = std::make_unique<Context>(image, std::span<const std::string>{}, std::move(providers),
            Context::Limits{8, 1000, 1024}, [&output](std::optional<nvm::Event> done) {
                if (!done) output = -1;
                else {
                    check(done->kind == nvm::Event::Kind::Completed, "request trapped unexpectedly");
                    output = done->status;
                }
            }, std::move(request));
        return dispatcher->admit(context);
    };
    const auto one = [&] {
        return dispatcher->run_one([&](Context& context, auto ticket, bool cancelled) {
            return context.step(ticket, cancelled, dispatcher);
        });
    };
    auto a = std::make_shared<Mailbox>(), b = std::make_shared<Mailbox>();
    int out_a = 0, out_b = 0, dumps_a = 0, dumps_b = 0;
    const auto id_a = add(a, dumps_a, out_a);
    const auto id_b = add(b, dumps_b, out_b);
    check(id_a && id_b && one() && one() && !one(), "executions did not park without occupying a worker");
    check(a->attempts == 0 && b->attempts == 0 && dumps_a == 1 && dumps_b == 1, "unexpected VM or provider progress");

    // A spurious wake on B must rearm its ticket and not invoke A's provider.
    std::jthread spurious([&] { b->ready->signal(); });
    spurious.join();
    check(one() && !one() && b->attempts == 1 && a->attempts == 0, "wrong wait resumed on a spurious wake");
    std::jthread b_producer([&] { b->publish(42); });
    b_producer.join();
    check(one() && one() && !one() && out_b == 42 && out_a == 0, "B did not complete independently of A");
    check(b->released == 1 && b->provider_gone == 1, "completed operation retained its resources");

    std::jthread a_producer([&] { a->publish(17); });
    a_producer.join();
    check(one() && one() && !one() && out_a == 17, "A's matching response was not delivered");

    int out_c = 0, out_d = 0, dumps_c = 0, dumps_d = 0;
    auto c = std::make_shared<Mailbox>(), d = std::make_shared<Mailbox>();
    const auto id_c = add(c, dumps_c, out_c);
    check(id_c && one() && !one() && dispatcher->cancel(id_c), "could not cancel a parked request");
    check(one() && out_c == -1 && c->cancelled == 1 && c->released == 1 && c->provider_gone == 1,
          "cancellation did not retire the provider and request");
    check(bool(add(d, dumps_d, out_d, /*early=*/true)), "could not reuse a cancelled request slot");
    std::jthread late_completion([&] { c->publish(99); });
    late_completion.join();
    check(one() && one() && !one() && out_d == 53 && out_c == -1,
          "late notification reached another context or early notification was lost");
    check(!dispatcher->active() && budget.snapshot().retained == nvm::ResourceAmounts{}, "request capacity leaked");
}
nvr::Image scoped_image(bool scope_cancel = false, bool scope_timer = false) {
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

void scoped_provider_runs() {
    using Context = server::RequestExecution;
    using Dispatch = Context::Dispatch;
    nvm::ResourceBudget budget(nvm::ResourceBudget::unlimited());
    auto dispatcher = std::make_shared<Dispatch>(3, budget);
    auto image = std::make_shared<const nvr::Image>(nvr::load(nvr::encode(scoped_image())));
    struct Fixture {
        std::vector<std::shared_ptr<Mailbox>> boxes{std::make_shared<Mailbox>(), std::make_shared<Mailbox>()};
        int result = 0;
        unsigned outcomes = 0;
        std::optional<nvm::TrapKind> trap;
    } a, b, c, limited;
    const auto add = [&](Fixture& fixture, std::uint64_t max_pending = 2) {
        Context::Services providers;
        providers.push_back(std::make_unique<Provider>(fixture.boxes));
        auto context = std::make_unique<Context>(image, std::span<const std::string>{}, std::move(providers),
             Context::Limits{2, 2000, 4096, max_pending}, [&fixture](std::optional<nvm::Event> done) {
                ++fixture.outcomes;
                if (!done) fixture.result = -1;
                else if (done->kind == nvm::Event::Kind::Trapped) fixture.trap = done->trap.kind;
                else fixture.result = done->status;
             });
        return dispatcher->admit(context);
    };
    const auto ready = [&] {
        for (unsigned turns = 0; turns < 200; ++turns) {
            if (!dispatcher->run_one([&](Context& context, auto ticket, bool cancelled) {
                    return context.step(ticket, cancelled, dispatcher);
                })) return;
        }
        throw std::runtime_error("scheduler did not park or complete its bounded tasks");
    };
    const auto id_a = add(a), id_b = add(b), id_c = add(c);
    check(id_a && id_b && id_c, "could not admit three executors");
    ready();
    for (auto* fixture : {&a, &b, &c}) {
        check(fixture->boxes[0]->sequence == 0 && fixture->boxes[1]->sequence == 1 && fixture->outcomes == 0,
              "each execution must park on its own sequences 0 and 1");
    }
    std::jthread p1([&] { b.boxes[1]->publish(40); a.boxes[0]->publish(10); });
    p1.join();
    ready();
    check(!a.outcomes && !b.outcomes && !c.outcomes, "one provider completion ended an unfinished scope");
    check(bool(dispatcher->cancel(id_c)), "whole-request cancellation was lost");
    ready();
    check(c.outcomes == 1 && c.result == -1, "wrong execution cancelled");
    for (const auto& box : c.boxes)
        check(box->cancelled == 1 && box->released == 1, "cancel did not clean up every pending operation");
    std::jthread p2([&] { b.boxes[0]->publish(70); a.boxes[1]->publish(20); c.boxes[1]->publish(99); });
    p2.join();
    ready();
    check(a.outcomes == 1 && b.outcomes == 1 && a.result == (10 | (20 << 8)) && b.result == (70 | (40 << 8)) && !a.trap && !b.trap,
          "scoped request results or completion domains mixed");
    check(bool(add(limited, 1)), "could not admit quota test");
    ready();
    check(limited.outcomes == 1 && limited.trap == nvm::TrapKind::RequestLimit &&
          limited.boxes[0]->cancelled == 1 && !limited.boxes[1]->ready, "second provider started before checking quota");
    check(!dispatcher->active() && budget.snapshot().retained == nvm::ResourceAmounts{}, "scoped execution credits leaked");
}

void scope_cancellation_and_timer_refusal() {
    using Context = server::RequestExecution;
    using Dispatch = Context::Dispatch;
    auto dispatcher = std::make_shared<Dispatch>(1, nvm::ResourceBudget(nvm::ResourceBudget::unlimited()));
    const auto image = std::make_shared<const nvr::Image>(nvr::load(nvr::encode(scoped_image(true))));
    std::vector boxes{std::make_shared<Mailbox>(), std::make_shared<Mailbox>(), std::make_shared<Mailbox>()};
    Context::Services providers;
    providers.push_back(std::make_unique<Provider>(boxes));
    std::optional<int> result;
    auto context = std::make_unique<Context>(image, std::span<const std::string>{}, std::move(providers),
                Context::Limits{2, 2000, 4096, 3}, [&](std::optional<nvm::Event> done) {
                    check(done && done->kind == nvm::Event::Kind::Completed, "scope cancel trapped");
                    result = done->status;
                });
    check(bool(dispatcher->admit(context)), "could not admit scope cancellation test");
    const auto ready = [&] {
        for (unsigned turns = 0; turns < 150; ++turns) {
            if (!dispatcher->run_one([&](Context& context, auto ticket, bool cancelled) {
                    return context.step(ticket, cancelled, dispatcher);
                })) return;
        }
        throw std::runtime_error("cancelled scope did not finish");
    };
    ready();
    check(boxes[0]->ready && boxes[1]->ready && boxes[2]->ready, "scope did not reach all provider waits");
    boxes[0]->publish(5);
    ready();
    check(result && *result == 0 && boxes[0]->cancelled == 0 && boxes[1]->cancelled == 1 && boxes[2]->cancelled == 1,
          "VM-level scope cancel did not drive both error continuations");
    check(!dispatcher->active(), "cancelled scope retained capacity");

    const auto timer = std::make_shared<const nvr::Image>(nvr::load(nvr::encode(scoped_image(false, true))));
    try {
        Context unsupported(timer, {}, {}, Context::Limits{2, 2000, 4096, 3}, [](auto) {});
        throw std::runtime_error("timer image was accepted by a profile without a timer reactor");
    } catch (const std::invalid_argument& problem) {
        check(std::string_view(problem.what()).find("timer") != std::string_view::npos, "wrong timer refusal");
    }
}

} // namespace

int main() {
    try {
        external_provider_runs();
        scoped_provider_runs();
        scope_cancellation_and_timer_refusal();
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
    std::cout << "asynchronous request execution checks passed\n";
}
