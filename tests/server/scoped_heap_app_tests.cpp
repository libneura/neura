#include "server/scoped_app_external_permits.hpp"
#include "server/scoped_app_registry.hpp"
#include "nvm/providers.hpp"

#include <fstream>
#include <iostream>

#ifdef __linux__
#include <fcntl.h>
#include <poll.h>
#endif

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
    explicit Driver(const nvr::Image& image, bool track = true, std::uint64_t request_steps = 0,
                    std::uint64_t run_steps = 200'000, int tier = 0, std::uint64_t heap_cells = 65'536,
                    std::uint64_t cleanup = 0, std::uint64_t margin = 0)
        : modes_(image.imports.size(), 2),
          vm(image, std::span<const std::string>{}, limits(image, track, request_steps, run_steps, tier, heap_cells, cleanup, margin)),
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
#ifdef __linux__
                if (external) admissions.push_back(external->begin(*receipt));
#endif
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
#ifdef __linux__
            if (external)
                check(external->cancellation_event(*event), "VM cancellation did not match a detached scoped receipt");
            else
#endif
                check(routes.cancellation_event(*event), "VM cancellation did not match scoped receipt");
            ++cancels;
            break;
        case nvm::Event::Kind::Waiting:
            ++waits;
            [[fallthrough]];
        case nvm::Event::Kind::Poll:
            check(!event->timer, "unsupported timer in shared heap profile");
            break;
        case nvm::Event::Kind::Completed:
            check(event->status == 0, "SDK App service failed");
            completed = true;
            break;
        case nvm::Event::Kind::Trapped:
            check(allow_trap, "unexpected SDK App service trap");
            failed = true;
            fault = event->trap;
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

    nvm::RunLimits limits(const nvr::Image& image, bool track, std::uint64_t request_steps,
                          std::uint64_t run_steps, int tier, std::uint64_t heap_cells,
                          std::uint64_t cleanup, std::uint64_t margin) const {
        nvm::RunLimits result;
        result.tier = tier;
        result.jit = jit::Mode::Off;
        result.tier_check_off = "scoped internal App fixture";
        result.max_tasks = 4;
        result.max_pending_requests = 4;
        result.max_heap_cells = heap_cells;
        result.max_steps = run_steps;
        result.scoped_app_request_steps = request_steps;
        result.scoped_app_cleanup_steps = cleanup;
        result.scoped_app_checkpoint_margin = margin;
        if (request_steps)
            for (std::uint32_t i = 0; i < image.imports.size(); ++i)
                if (image.imports[i].name == "neura.service.scoped.receive")
                    result.scoped_app_receive_import = i;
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
#ifdef __linux__
    std::unique_ptr<server::ScopedAppExternalPermits> external;
    std::vector<server::ScopedAppExternalPermits::Admission> admissions;
#endif
    unsigned responses = 0, cancels = 0, waits = 0;
    nvm::Trap fault;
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

#ifdef __linux__
using External = server::ScopedAppExternalPermits;
using Publish = server::ScopedAppExternal::Publish;

const Registry::Receipt& receipt_for(const Driver& driver, Registry::Key key) {
    const auto it = std::ranges::find_if(driver.permits, [&](const auto& receipt) { return receipt.request == key; });
    check(it != driver.permits.end(), "missing required detached request permit");
    return *it;
}

External::Completion publisher(Driver& driver, const Registry::Receipt& receipt) {
    auto result = driver.external->take_completion(receipt);
    check(result.has_value() && !driver.external->take_completion(receipt), "detached producer missing or issued twice");
    return *result;
}

void check_pulse(const Driver& driver) {
    pollfd watch{driver.external->descriptor(), POLLIN, 0};
    check(watch.fd >= 0 && ::poll(&watch, 1, 0) == 1 && (watch.revents & POLLIN),
          "one eventfd did not retain detached completion readiness");
}

void detached_heap(const nvr::Image& image, Stop stop) {
    Driver driver(image);
    driver.external = std::make_unique<External>(driver.routes, 2);
    const auto deadline = Registry::Clock::now() + (stop == Stop::Timeout ? 150ms : 2s);
    auto a = driver.enqueue("/?alpha", deadline);
    auto b = driver.enqueue("/?beta");
    driver.until([&] { return driver.receive.size() == 2; });
    for (auto receive : driver.receive) check(driver.routes.settle(receive), "could not assign detached App request");
    driver.until([&] { return driver.permits.size() == 2; });
    check(driver.admissions == std::vector<External::Admission>(2, External::Admission::Staged) &&
          driver.external->physical_stats().physical_pending == 2, "two actual same-heap permits did not stage");
    const auto first = receipt_for(driver, a), second = receipt_for(driver, b);
    check(first.owner.task != second.owner.task && first.owner.scope != second.owner.scope &&
          driver.routes.permit_deadline(first) == deadline, "receipt was detached from exact task scope or original deadline");
    auto wrong = first;
    wrong.owner.scope = second.owner.scope;
    check(!driver.routes.permit_deadline(wrong) && !driver.external->take_completion(wrong) &&
          driver.external->begin(wrong) == External::Admission::Stale &&
          driver.external->begin(first) == External::Admission::Stale, "mixed or duplicate scoped authority escaped");
    const auto alpha = publisher(driver, first), beta = publisher(driver, second);
    Publish beta_result = Publish::Closed;
    std::jthread foreign([&] { beta_result = beta.ready(); });
    foreign.join();
    check(beta_result == Publish::Queued && beta.ready() == Publish::Duplicate && !driver.routes.take(b),
          "detached producer committed instead of publishing one hint");
    check_pulse(driver);
    driver.external->service();
    reply(driver.fetch(b), "beta:11");
    check(driver.vm.scoped_host_task_live(first.owner.task, first.owner.scope) && driver.responses == 1,
          "one receipt resumed the other task or retired the heap");
    auto later = driver.enqueue("/?later");
    check(later.slot == b.slot && later.generation != b.generation &&
          !driver.routes.permit_deadline(second) && !driver.external->take_completion(second),
          "reuse accepted retired request authority");
    if (stop == Stop::Cancel) {
        // Queue readiness before requesting cancellation; it has not
        // crossed the VM owner commitment edge.
        check(alpha.ready() == Publish::Queued && driver.external->cancel(a) &&
              driver.external->physical_stats().physical_pending == 1,
              "logical cancellation lost independent physical credit");
    } else if (stop == Stop::Timeout) {
        std::this_thread::sleep_until(deadline);
        check(alpha.ready() == Publish::Queued && !driver.routes.permit_deadline(first),
              "deadline failed to invalidate an otherwise ready result");
    } else {
        check(alpha.ready() == Publish::Queued, "live scope went missing");
    }
    check_pulse(driver);
    driver.external->service();
    const auto alpha_result = driver.fetch(a);
    if (stop == Stop::None) reply(alpha_result, "alpha:12");
    else {
        check(alpha_result.result == (stop == Stop::Cancel ? Registry::Result::Cancelled : Registry::Result::Timeout) &&
              !alpha_result.response && driver.cancels == 1 && driver.responses == 1,
              "a late receipt mutated shared state or yielded a second result");
    }
    check(alpha.ready() == Publish::Closed && driver.external->physical_stats().physical_pending == 0 &&
          driver.external->physical_stats().completed == 2 &&
          driver.external->physical_stats().late == (stop == Stop::None ? 0u : 1u), "receipt accounting did not retire exactly once");
    driver.until([&] { return driver.receive.size() == 3; });
    check(driver.routes.settle(driver.receive.back()), "reused logical slot could not be assigned");
    driver.until([&] { return driver.permits.size() == 3; });
    auto renewed = publisher(driver, receipt_for(driver, later));
    check(alpha.ready() == Publish::Closed && beta.ready() == Publish::Closed && renewed.ready() == Publish::Queued,
          "retired physical generation affected the new request");
    driver.external->service();
    reply(driver.fetch(later), stop == Stop::None ? "later:13" : "later:12");
    driver.until([&] { return driver.completed; });
}

void detached_busy(const nvr::Image& image) {
    Driver driver(image);
    driver.external = std::make_unique<External>(driver.routes, 1);
    auto a = driver.enqueue("/?alpha");
    auto b = driver.enqueue("/?beta");
    driver.until([&] { return driver.receive.size() == 2; });
    check(driver.routes.settle(driver.receive[0]), "first request could not proceed");
    driver.until([&] { return driver.permits.size() == 1; });
    const auto alpha = publisher(driver, receipt_for(driver, a));
    check(driver.external->cancel(a) && driver.fetch(a).result == Registry::Result::Cancelled,
          "could not retire first logical scope without a physical completion");
    check(driver.routes.settle(driver.receive[1]), "peer could not proceed");
    driver.until([&] { return driver.permits.size() == 2; });
    check(driver.admissions.back() == External::Admission::Busy &&
          driver.external->physical_stats().physical_pending == 1 && !driver.external->take_completion(receipt_for(driver, b)) &&
          driver.fetch(b).result == Registry::Result::Unanswered && driver.responses == 0,
          "adapter fell back to inline work or returned physical credit early");
    check(alpha.ready() == Publish::Queued, "pending physical work was destroyed before completion");
    driver.external->service();
    check(driver.external->physical_stats().late == 1, "late receipt was not charged to the original physical credit");
    auto c = driver.enqueue("/?after");
    driver.until([&] { return driver.receive.size() == 3; });
    check(driver.routes.settle(driver.receive.back()), "new request after physical cleanup was not assigned");
    driver.until([&] { return driver.permits.size() == 3; });
    auto ready = publisher(driver, receipt_for(driver, c));
    const auto cutoff = Registry::Clock::now() + 1s;
    driver.external->begin_drain(cutoff);
    check(!driver.routes.enqueue("/?after-drain", cutoff), "draining admitted another request");
    check(ready.ready() == Publish::Queued, "admitted permit did not retain grace period");
    driver.external->service();
    reply(driver.fetch(c), "after:11");
    const int descriptor = driver.external->descriptor();
    driver.external->begin_drain(Registry::Clock::now());
    check(descriptor >= 0 && ::fcntl(descriptor, F_GETFD) < 0 && errno == EBADF &&
          driver.external->physical_stats().mailbox_closed, "drained eventfd remained live");
    driver.until([&] { return driver.completed; });
}

void detached_cutoff(const nvr::Image& image) {
    Driver driver(image);
    driver.external = std::make_unique<External>(driver.routes, 2);
    auto a = driver.enqueue("/?cut-a");
    auto b = driver.enqueue("/?cut-b");
    driver.until([&] { return driver.receive.size() == 2; });
    for (auto receive : driver.receive) check(driver.routes.settle(receive), "cutoff request could not start");
    driver.until([&] { return driver.permits.size() == 2; });
    const auto alpha = publisher(driver, receipt_for(driver, a));
    const auto beta = publisher(driver, receipt_for(driver, b));
    check(alpha.ready() == Publish::Queued, "pre-cutoff completion not queued");
    const int descriptor = driver.external->descriptor();
    Publish concurrent = Publish::Duplicate;
    std::jthread publisher_at_cutoff([&] { concurrent = beta.ready(); });
    driver.external->begin_drain(Registry::Clock::now());
    publisher_at_cutoff.join();
    check(concurrent != Publish::Duplicate, "first concurrent cutoff publication was not recognized");
    check(driver.fetch(a).result == Registry::Result::Cancelled && driver.fetch(b).result == Registry::Result::Cancelled &&
          driver.responses == 0 && driver.cancels == 2, "forced cutoff committed queued readiness or failed a scoped cancel");
    auto stats = driver.external->physical_stats();
    check(stats.physical_pending == 0 && stats.closed == 2 && stats.completed == 0 && stats.mailbox_closed &&
          beta.ready() == Publish::Closed && alpha.ready() == Publish::Closed &&
          ::fcntl(descriptor, F_GETFD) < 0 && errno == EBADF, "forced cutoff left physical resources or producer routes live");
    driver.external->service();
}

void detached_trap(const nvr::Image& image) {
    Driver driver(image);
    driver.allow_trap = true;
    driver.external = std::make_unique<External>(driver.routes, 2);
    auto a = driver.enqueue("/?trap");
    auto b = driver.enqueue("/?peer");
    driver.until([&] { return driver.receive.size() == 2; });
    for (auto receive : driver.receive) check(driver.routes.settle(receive), "fault fixture rejected assignment");
    driver.until([&] { return driver.permits.size() == 2; });
    const auto trigger = publisher(driver, receipt_for(driver, a));
    const auto peer = publisher(driver, receipt_for(driver, b));
    check(trigger.ready() == Publish::Queued, "trap scope was not ready");
    driver.external->service();
    driver.until([&] { return driver.failed; });
    check(driver.fetch(a).result == Registry::Result::Fault && driver.fetch(b).result == Registry::Result::Fault &&
          driver.responses == 1 && driver.external->physical_stats().physical_pending == 1,
          "fatal trap exposed buffered response or abandoned external accounting");
    check(peer.ready() == Publish::Queued, "physical receipt could not retire after VM fault");
    driver.external->service();
    check(driver.external->physical_stats().late == 1 && driver.external->physical_stats().physical_pending == 0,
          "after-fault cleanup attempted to reach the destroyed VM scope");
}

void detached_synthetic_refusal(const nvr::Image& image) {
    Driver driver(image);
    Registry synthetic(driver.vm, 1, {[](const void*) noexcept { return Registry::Clock::time_point{}; }, nullptr});
    bool rejected = false;
    try { External gate(synthetic, 1); }
    catch (const std::invalid_argument&) { rejected = true; }
    check(rejected, "synthetic/replay clock accepted a physical completion adapter");
}
#endif

void request_step_boundaries(const nvr::Image& image) {
    const auto exhaust = [&](std::uint64_t request_steps, std::uint64_t run_steps,
                             std::uint64_t spent, std::string detail) {
        Driver driver(image, true, request_steps, run_steps);
        driver.allow_trap = true;
        const auto a = driver.enqueue("/?budget-a");
        const auto b = driver.enqueue("/?budget-b");
        driver.until([&] { return driver.receive.size() == 2 && driver.waits != 0; });
        const auto steps = driver.vm.steps();
        const auto& first = driver.receive.front();
        const auto& other = driver.receive.back();
        check(!driver.vm.start_scoped_app_request_budget(other.owner.task, first.sequence) &&
              !driver.vm.start_scoped_app_request_budget(first.owner.task, first.sequence + 1000),
              "another parked task or stale sequence acquired request step credit");
        check(driver.routes.settle(first) &&
              !driver.vm.start_scoped_app_request_budget(first.owner.task, first.sequence),
              "completed assignment did not consume the grant authority exactly once");
        driver.until([&] { return driver.failed; });
        if (driver.vm.steps() != steps + spent || driver.fault.kind != nvm::TrapKind::StepLimit ||
            !driver.fault.detail.starts_with(detail + " (task ") || !driver.permits.empty() || driver.responses != 0)
            throw std::runtime_error("unexpected pre-effect step boundary: spent " +
                std::to_string(driver.vm.steps() - steps) + " expected " + std::to_string(spent) +
                ", " + driver.fault.detail);

        check(driver.fetch(a).result == Registry::Result::Fault && driver.fetch(b).result == Registry::Result::Fault,
              "hard exhausted run exposed a staged outcome");
        return steps;
    };

    const auto before = exhaust(1, 200'000, 1, "1 logical steps of a scoped App request");
    exhaust(4, before + 2, 2, std::to_string(before + 2) + " steps");

    for (const auto track : {false, true}) {
        bool refused = false;
        try { Driver unsupported(image, track, 1, 200'000, track ? 1 : 0); }
        catch (const std::invalid_argument&) { refused = true; }
        check(refused, "step budget silently accepted disabled tracking or an unsupported tier");
    }
}

void request_resume_heap_fault(const nvr::Image& image) {
    const std::string large_target = "/" + std::string(255, 'x');
    const auto park = [&](Driver& driver) {
        const auto a = driver.enqueue(large_target);
        const auto b = driver.enqueue("/peer");
        driver.until([&] { return driver.receive.size() == 2 && driver.waits != 0; });
        return std::array{a, b};
    };

    Driver probe(image);
    (void)park(probe);
    // Admit the app's actual startup allocation, but leave no guarantee
    // that the large host result can materialize into its parked frame.
    Driver limited(image, true, 512, 200'000, 0, probe.vm.peak_heap_cells());
    limited.allow_trap = true;
    const auto keys = park(limited);
    const auto steps = limited.vm.steps();
    const auto first = limited.receive.front();
    check(first.request == keys[0] && limited.routes.settle(first) && limited.vm.scoped_host_run_failed(),
          "materialization fault did not terminate the VM at assignment settlement");
    limited.until([&] { return limited.failed; });
    check(limited.fault.kind == nvm::TrapKind::HeapLimit && limited.vm.steps() == steps &&
          limited.responses == 0 && limited.permits.empty() && !limited.routes.settle(first) &&
          !limited.vm.start_scoped_app_request_budget(first.owner.task, first.sequence) &&
          !limited.routes.enqueue("/after-failed-resume", Registry::Clock::now() + 1s),
          "failed resume scheduled guest work, reused admission, or reissued a retired allowance");
    for (const auto key : keys)
        check(limited.fetch(key).result == Registry::Result::Fault,
              "failed assignment materialization allowed a staged scope result");
}

void soft_budget_checkpoint(const nvr::Image& image) {
    Driver driver(image, true, 4'096, 200'000, 0, 65'536, 512, 3'280);
    bool refused_synthetic = false;
    try {
        Registry synthetic(driver.vm, 1, {[](const void*) noexcept { return Registry::Clock::time_point{}; }, nullptr});
    } catch (const std::invalid_argument&) { refused_synthetic = true; }
    check(refused_synthetic, "soft exhaustion accepted an unreplayable synthetic-clock configuration");

    const auto heavy = driver.enqueue("/?soft-permit");
    const auto peer = driver.enqueue("/?peer");
    driver.until([&] { return driver.receive.size() == 2; });
    for (const auto& slot : driver.receive) check(driver.routes.settle(slot), "checkpoint scope did not start");
    driver.until([&] { return driver.permits.size() == 2; });
    const auto permit_for = [&](Registry::Key key) {
        const auto it = std::ranges::find_if(driver.permits, [&](const auto& each) { return each.request == key; });
        check(it != driver.permits.end(), "checkpoint did not belong to its actual scope");
        return *it;
    };
    const auto blocked = permit_for(heavy);
    const auto allowed = permit_for(peer);
    check(!driver.vm.cancel_scoped_app_at_budget_checkpoint(allowed.owner.task, blocked.owner.scope, blocked.sequence),
          "cross-scope or obsolete budget checkpoint was accepted");
    check(!driver.routes.settle(blocked) && !driver.routes.settle(blocked) && driver.routes.settle(allowed),
          "budget checkpoint granted prohibited work or cancelled an unrelated request");
    const auto exhausted = driver.fetch(heavy);
    check(exhausted.result == Registry::Result::BudgetExhausted && !exhausted.response && driver.cancels == 1,
          "soft exhaustion did not retire through exactly one authoritative VM cancellation");
    reply(driver.fetch(peer), "peer:11");

    const auto later = driver.enqueue("/?later");
    driver.until([&] { return driver.receive.size() == 3; });
    check(driver.routes.settle(driver.receive.back()), "soft exhaustion did not free capacity for a new scope");
    driver.until([&] { return driver.permits.size() == 3; });
    check(driver.routes.settle(permit_for(later)), "a later request inherited an exhausted allowance");
    reply(driver.fetch(later), "later:12");
    driver.until([&] { return driver.completed; });
}

void reserved_cleanup_limits(const nvr::Image& image) {
    for (const bool ignore : {false, true}) {
        Driver driver(image, true, 4'096, 200'000, 0, 65'536, 512, 3'280);
        driver.allow_trap = true;
        const auto request = driver.enqueue(ignore ? "/?soft-ignore" : "/?before-checkpoint-hard");
        (void)driver.enqueue("/?unaffected-until-hard-fault");
        driver.until([&] { return driver.receive.size() == 2; });
        check(driver.routes.settle(driver.receive.front()), "limited scope did not start");
        if (ignore) {
            driver.until([&] { return !driver.permits.empty(); });
            check(!driver.routes.settle(driver.permits.front()), "non-cooperative probe never entered soft cancellation");
        }
        driver.until([&] { return driver.failed; });
        const auto detail = ignore ? "scoped App cleanup exhausted its 512 logical-step reserve"
                                   : "scoped App ordinary work reached the reserved cleanup allowance";
        check(driver.fault.kind == nvm::TrapKind::StepLimit && driver.fault.detail.starts_with(detail) &&
              driver.cancels == (ignore ? 1u : 0u) && driver.permits.size() == (ignore ? 1u : 0u) &&
              driver.responses == 0 && driver.fetch(request).result == Registry::Result::Fault,
              "work borrowed reserved cleanup or ignored the hard cap after cooperative cancellation was offered");
    }
}

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected compiled SDK App fixture");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "could not read SDK App fixture");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>{});
        const auto image = nvr::load(bytes);
        request_step_boundaries(image);
        request_resume_heap_fault(image);
        soft_budget_checkpoint(image);
        reserved_cleanup_limits(image);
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
