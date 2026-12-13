#include "server/scoped_app_registry.hpp"
#include "nvm/providers.hpp"

#include <fstream>
#include <iostream>

using namespace neura;
using namespace std::chrono_literals;
using Registry = server::ScopedAppRegistry;
using Kind = Registry::Receipt::Kind;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

const nvm::HostType word{nvr::TypeKind::Unsigned, 64};
const nvm::HostType number{nvr::TypeKind::Unsigned, 32};
const nvm::HostType text{nvr::TypeKind::Text};

class Signature final : public nvm::HostService {
public:
    explicit Signature(nvm::HostSignature signature) : signature_(std::move(signature)) {}
    const nvm::HostSignature& signature() const override { return signature_; }
    nvm::HostCompletion invoke(const nvm::HostRequest&) override {
        throw std::logic_error("fixture handles only scoped host events");
    }
private:
    const nvm::HostSignature signature_;
};

class Driver {
public:
    explicit Driver(const nvr::Image& image, bool track = true)
        : modes_(image.imports.size(), 2), vm(image, std::span<const std::string>{}, limits(track)),
          routes(vm, 2) {
        check(image.transferable_layouts.has_value() && !image.native_library && image.callbacks.empty(),
              "fixture needs a non-native scoped application");
        Signature* addresses[] = {&receive_, &permit_, &respond_};
        nvm::HostRegistry registry;
        for (auto* service : addresses) registry.add(*service);
        const auto bound = nvm::bind(image, registry);
        for (auto* service : bound.services) {
            if (service == &receive_) operations_.push_back(Kind::Assign);
            else if (service == &permit_) operations_.push_back(Kind::Permit);
            else if (service == &respond_) operations_.push_back(Kind::Respond);
            else throw std::runtime_error("unexpected scoped App provider");
        }
    }

    Registry::Key enqueue(std::string target, Registry::Clock::time_point end = Registry::Clock::now() + 2s) {
        auto result = routes.enqueue(std::move(target), end);
        check(result.has_value(), "valid App scope was not admitted");
        return *result;
    }

    void step() {
        const auto event = vm.advance_slice(1);
        if (!event) return;
        switch (event->kind) {
        case nvm::Event::Kind::HostRequest: {
            check(event->request.import < operations_.size() && vm.scoped_host_request_scope(event->task, event->request.sequence), "host request missed scoped authority");
            const auto& args = event->request.arguments;
            switch (operations_[event->request.import]) {
            case Kind::Assign: {
                auto receipt = routes.assign(*event);
                check(receipt.has_value() && !routes.assign(*event), "assignment duplicated or lacked a structured owner");
                receive.push_back(*receipt);
                break;
            }
            case Kind::Permit: {
                check(args.size() == 1, "invalid permit ABI");
                auto forged = *event;
                forged.request.sequence += 1000;
                check(!routes.permit(forged, args[0].bits), "fabricated sequence matched a real scope");
                check(!routes.permit(*event, args[0].bits == 1 ? 2 : 1), "another request's guest token authorized a permit");
                auto receipt = routes.permit(*event, args[0].bits);
                check(receipt.has_value(), "exact scoped permit denied");
                permits.push_back(*receipt);
                break;
            }
            case Kind::Respond: {
                check(args.size() == 3, "invalid response ABI");
                auto receipt = routes.respond(*event, args[0].bits, static_cast<std::uint32_t>(args[1].bits), args[2].bytes);
                check(receipt.has_value() && !routes.take(receipt->request), "buffered reply escaped its awaiting scope");
                check(routes.settle(*receipt) && !routes.take(receipt->request), "reply escaped before structured completion");
                ++responses;
                break;
            }
            }
            break;
        }
        case nvm::Event::Kind::Cancel:
            check(routes.cancellation_event(*event), "VM cancellation did not match scoped receipt");
            ++cancels;
            break;
        case nvm::Event::Kind::Poll:
        case nvm::Event::Kind::Waiting:
            check(!event->timer, "unsupported timer in shared heap profile");
            break;
        case nvm::Event::Kind::Completed:
            check(event->status == 0, "SDK App service failed");
            completed = true;
            break;
        case nvm::Event::Kind::Trapped:
            check(allow_trap, "unexpected SDK App service trap");
            failed = true;
            break;
        }
    }

    template <class Predicate>
    void until(Predicate done) {
        for (unsigned step_count = 0; step_count < 100000; ++step_count) {
            if (done()) return;
            step();
        }
        throw std::runtime_error("scoped App failed to make progress");
    }

    Registry::Outcome fetch(Registry::Key known) {
        std::optional<Registry::Outcome> out;
        until([&] { out = routes.take(known); return out.has_value(); });
        return std::move(*out);
    }

    nvm::RunLimits limits(bool track) const {
        nvm::RunLimits result;
        result.tier = 0;
        result.jit = jit::Mode::Off;
        result.tier_check_off = "scoped internal App fixture";
        result.max_tasks = 4;
        result.max_pending_requests = 4;
        result.max_heap_cells = 65536;
        result.max_steps = 200000;
        result.host_modes = &modes_;
        result.host_scope_tracking = track;
        return result;
    }

private:
    const std::vector<std::uint8_t> modes_;
    Signature receive_{{"neura.service.scoped.receive", 1, {}, {nvr::TypeKind::Object, {word, text}}, number}};
    Signature permit_{{"neura.service.scoped.permit", 1, {word}, {}, number}};
    Signature respond_{{"neura.service.scoped.respond", 1, {word, number, text}, {}, number}};
    std::vector<Kind> operations_;

public:
    nvm::Execution vm;
    Registry routes;
    std::vector<Registry::Receipt> receive;
    std::vector<Registry::Receipt> permits;
    unsigned responses = 0, cancels = 0;
    bool completed = false, allow_trap = false, failed = false;
};

void reply(const Registry::Outcome& out, std::string_view body) {
    check(out.result == Registry::Result::Response && out.response &&
          out.response->status == 200 && out.response->body == body,
          "SDK App response did not see selected shared state or leaked request-local data");
}

enum class Stop { None, Cancel, Timeout };

void shared_heap(const nvr::Image& image, Stop stop) {
    Driver driver(image);
    const auto deadline = Registry::Clock::now() + (stop == Stop::Timeout ? 150ms : 2s);
    auto a = driver.enqueue("/?alpha", deadline);
    auto b = driver.enqueue("/?beta");
    check(!driver.routes.enqueue("/?overflow", Registry::Clock::now() + 2s), "shared heap admission exceeded capacity");
    driver.until([&] { return driver.receive.size() == 2; });
    const auto r1 = driver.receive[0], r2 = driver.receive[1];
    check(r1.request == a && r2.request == b &&
          r1.owner.task != r2.owner.task && r1.owner.scope != r2.owner.scope,
          "two actual App requests did not receive distinct structured authorities");
    auto mixed = r1;
    mixed.owner = r2.owner;
    check(!driver.routes.settle(mixed) && !driver.vm.cancel_scoped_host_task(r1.owner.task, r2.owner.scope),
          "cross-scope completion or VM cancellation was accepted");
    check(driver.routes.settle(r2) && driver.routes.settle(r1) && !driver.routes.settle(r2),
          "exact out-of-order assignment completion was not once-only");
    driver.until([&] { return driver.permits.size() == 2; });

    const auto position = [&](Registry::Key wanted) {
        return std::ranges::find_if(driver.permits, [&](const auto& receipt) { return receipt.request == wanted; });
    };
    const auto b_pos = position(b), a_pos = position(a);
    check(b_pos != driver.permits.end() && a_pos != driver.permits.end(), "actual request scopes lost their permits");
    const auto a_wait = *a_pos, b_wait = *b_pos;
    if (stop == Stop::Cancel)
        check(driver.routes.cancel(a), "live scope could not be cancelled through VM authority");
    else if (stop == Stop::Timeout) {
        check(!driver.routes.cancel(a, Registry::Result::Timeout), "deadline was declared early");
        std::this_thread::sleep_until(deadline);
        driver.routes.expire();
    }
    if (stop != Stop::None)
        check(!driver.routes.settle(a_wait) &&
              !driver.vm.scoped_host_request_scope(a_wait.owner.task, a_wait.sequence),
              "revoked scope kept its old VM authority or receipt");
    check(driver.routes.settle(b_wait), "out-of-order peer scope was cancelled or routed incorrectly");
    reply(driver.fetch(b), "beta:11");
    check(!driver.completed, "peer required retiring the entire App heap");
    if (stop == Stop::None)
        check(driver.vm.scoped_host_task_live(a_wait.owner.task, a_wait.owner.scope),
              "peer did not independently complete while a different scope was still waiting");

    auto later = driver.enqueue("/?later");
    check(later.slot == b.slot && later.generation != b.generation && !driver.routes.settle(b_wait) &&
          !driver.routes.cancel(b), "reused request slot accepted obsolete receipts");

    if (stop != Stop::None) {
        const auto out = driver.fetch(a);
        const auto wanted = stop == Stop::Timeout ? Registry::Result::Timeout : Registry::Result::Cancelled;
        check(out.result == wanted && !out.response && driver.cancels == 1,
              "actual VM cancel did not revoke exactly one request");
    } else {
        check(driver.routes.settle(a_wait), "consenting permit was not delivered");
        reply(driver.fetch(a), "alpha:12");
    }

    driver.until([&] { return driver.receive.size() == 3; });
    check(driver.receive.back().request == later && driver.routes.settle(driver.receive.back()),
          "later scope did not get its own actual VM request");
    driver.until([&] { return driver.permits.size() == 3; });
    check(driver.routes.settle(driver.permits.back()), "later scope could not resume");
    reply(driver.fetch(later), stop == Stop::None ? "later:13" : "later:12");
    driver.until([&] { return driver.completed; });
    check(driver.responses == (stop == Stop::None ? 3u : 2u), "wrong number of scoped App responses");
    const auto queued = driver.enqueue("/?never");
    driver.routes.begin_drain(Registry::Clock::now());
    check(!driver.routes.enqueue("/?after-drain", Registry::Clock::now() + 2s) &&
          driver.fetch(queued).result == Registry::Result::Cancelled, "registry drain kept unused work");
}

void revoked_admission(const nvr::Image& image) {
    Driver driver(image);
    const auto revoked = driver.enqueue("/?revoked");
    check(driver.routes.cancel(revoked), "queued request could not be revoked");
    const auto healthy = driver.enqueue("/?healthy");
    check(!driver.routes.enqueue("/?overflow", Registry::Clock::now() + 2s),
          "queued revocation released an unconsumed admission");
    driver.until([&] { return !driver.receive.empty(); });
    check(driver.receive.front().request == healthy && driver.fetch(revoked).result == Registry::Result::Cancelled,
          "scheduler admitted a previously revoked request");
}

void trapped_heap(const nvr::Image& image) {
    Driver driver(image);
    driver.allow_trap = true;
    const auto trap = driver.enqueue("/?trap");
    const auto peer = driver.enqueue("/?peer");
    driver.until([&] { return driver.receive.size() == 2; });
    check(driver.routes.settle(driver.receive[0]) && driver.routes.settle(driver.receive[1]),
          "trapping fixture failed before initial admission");
    driver.until([&] { return driver.permits.size() == 2; });
    check(driver.permits[0].request == trap && driver.routes.settle(driver.permits[0]),
          "trapping fixture did not reach its staged response");
    driver.until([&] { return driver.failed; });
    check(driver.responses == 1 && driver.fetch(trap).result == Registry::Result::Fault &&
          driver.fetch(peer).result == Registry::Result::Fault &&
          !driver.routes.settle(driver.permits[1]) &&
          !driver.routes.enqueue("/?after-fault", Registry::Clock::now() + 2s),
          "trapped service exposed its staged success or resumed pending siblings");
}

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected compiled SDK App fixture");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "could not read SDK App fixture");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>{});
        const auto image = nvr::load(bytes);
        shared_heap(image, Stop::None);
        shared_heap(image, Stop::Cancel);
        shared_heap(image, Stop::Timeout);
        trapped_heap(image);
        revoked_admission(image);

        Driver no_profile(image, false);
        const auto next = no_profile.vm.advance();
        check(next.kind == nvm::Event::Kind::HostRequest && !no_profile.vm.scoped_host_request_scope(next.task, next.request.sequence) &&
              !no_profile.routes.assign(next) && !no_profile.vm.cancel_scoped_host_task(next.task, 1),
              "default VM exposed opt-in request authority");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
