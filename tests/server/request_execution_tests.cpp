#include "server/request_execution.hpp"
#include "nvm/tier1.hpp"
#include "server/request_worker.hpp"
#include "worker_mux_fixture.hpp"

#include <atomic>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
using namespace neura;
using neura::testing::worker_mux_fixture::scoped_image;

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

// However a worker was started, the native code of a request has the worker's
// limit and not that of another process.
void worker_tiers_have_the_limit_of_a_worker() {
    const auto image = request_image();
    const auto most = server::worker_tier_options().native_code_bytes;
    check(most < nvm::TierOptions{}.native_code_bytes, "a worker may make as much native code as another process");
    const auto limited = [&](const nvm::TierCache* tiers) {
        return tiers && tiers->options().native_code_bytes == most && !tiers->options().record_statistics;
    };
    server::WorkerOptions options;
    std::optional<nvm::TierCache> own;
    check(limited(server::worker_tiers(own, options, image, nullptr)) && own, "a worker started without tiers has no limit of its own");
    nvm::TierCache inherited(image, server::worker_tier_options());
    own.reset();
    check(server::worker_tiers(own, options, image, &inherited) == &inherited && !own, "a one-shot worker left its inherited tiers");
    options.reuse = true;
    const auto* renewed = server::worker_tiers(own, options, image, &inherited);
    check(limited(renewed) && renewed != &inherited && &*own == renewed, "a request of a reusable worker has no tiers of its own");
    options.tier = 0;
    own.reset();
    check(!server::worker_tiers(own, options, image, nullptr) && !own, "tier 0 has tiers");
}

} // namespace

int main() {
    try {
        external_provider_runs();
        scoped_provider_runs();
        scope_cancellation_and_timer_refusal();
        worker_tiers_have_the_limit_of_a_worker();
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
    std::cout << "asynchronous request execution checks passed\n";
}
