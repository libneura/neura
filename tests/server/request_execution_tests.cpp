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
    explicit Provider(std::shared_ptr<Mailbox> box, bool early) : box_(std::move(box)), early_(early) {}
    ~Provider() override { ++box_->provider_gone; }

    const nvm::HostSignature& signature() const override { return signature_; }

    Started begin_async(const nvm::HostRequest& request, std::shared_ptr<server::RequestReadiness> ready) override {
        check(request.sequence == 0, "request sequence differs");
        box_->ready = std::move(ready);
        if (early_) box_->publish(53);
        nvm::PendingOperation operation;
        operation.attempt = [lease = std::make_shared<Lease>(box_)](bool cancel) -> std::optional<nvm::HostCompletion> {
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
    std::shared_ptr<Mailbox> box_;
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
        providers.push_back(std::make_unique<Provider>(std::move(box), early));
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

} // namespace

int main() {
    try {
        external_provider_runs();
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
    std::cout << "asynchronous request execution checks passed\n";
}
