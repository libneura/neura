#include "nvm/driver.hpp"
#include "nvm/parallel_trace_async_host.hpp"
#include "nvm/providers.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <deque>
#include <fstream>
#include <iostream>

namespace {
using namespace neura;
namespace pt = nvm::parallel_trace;
using Transcript = pt::AsyncHostTranscript;
constexpr std::size_t capacity = 8;
const std::vector<std::uint8_t> modes{1};
void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

class VirtualClock final : public nvm::TaskClock {
public:
    std::int64_t now() override { return sample; }
    void wait_until(std::int64_t) override { throw std::logic_error("capture unexpectedly waited on the host"); }
    bool virtual_time() const override { return true; }
    std::int64_t sample = 0;
};

nvm::RunLimits limits() {
    nvm::RunLimits out;
    out.max_steps = 100'000;
    out.tier = 0;
    out.jit = jit::Mode::Off;
    out.tier_check_off = "internal ordinary async host transcript";
    out.host_modes = &modes;
    out.host_scope_tracking = true;
    out.task_quantum = 1;
    return out;
}

void validate(const nvr::Image& image) {
    check(image.transferable_layouts.has_value() && image.imports.size() == 1 && !image.native_library &&
          image.callbacks.empty(), "image is outside the ordinary bounded asynchronous profile");
    const auto& entry = image.imports.front();
    check(entry.name == "neura.clock.sleep" && entry.interface_version == 1 && entry.parameter_types.size() == 1 &&
          image.types.at(entry.parameter_types[0]) == nvr::Type{nvr::TypeKind::Signed, 64} &&
          image.types.at(entry.success_type) == nvr::Type{nvr::TypeKind::Void} &&
          image.types.at(entry.error_type) == nvr::Type{nvr::TypeKind::Unsigned, 32},
          "unexpected ordinary sleep v1 signature");
    using Op = nvr::SchedulerOp;
    for (const auto& fn : image.functions) for (const auto& block : fn.blocks) for (const auto& exit : block.exits) {
        if (exit.kind == nvr::ExitKind::State && exit.operation == nvr::StateOp::RegisterSoftCell)
            throw pt::InvalidCapture("soft eviction is not represented by the ordinary async fixture");
        if (exit.kind != nvr::ExitKind::Scheduler) continue;
        switch (exit.scheduler) {
        case Op::ScopeEnter:
            if (exit.arguments.empty()) break;
            [[fallthrough]];
        default:
            throw pt::InvalidCapture("unsupported scheduler action in ordinary async fixture");
        case Op::ScopeExit:
        case Op::Spawn:
        case Op::Join:
            break;
        }
    }
}

pt::Manifest manifest(std::span<const std::uint8_t> raw) {
    util::Sha256 id;
    id.update("ordinary sleep-v1 staged host transcript; same-build V1; q1 steps100000 two parked origin scopes; now0");
    id.update(raw);
    return id.finish();
}

Transcript::Origin parked(const nvm::Execution& run, std::uint64_t task, std::uint64_t sequence) {
    return {task, run.scoped_host_request_scope(task, sequence), sequence};
}

struct Issued {
    Transcript::Receipt receipt;
    nvm::HostRequest copy;
};

enum class End { Normal, Refuse, Abandon, Denied, Stale, Unpublished };

class OwnedRun {
public:
    OwnedRun(const nvr::Image& image, Transcript& transcript) : transcript_(transcript), vm_(image, {}, limits()) {}
    std::array<Issued, 2> park_both() {
        for (unsigned spin = 0; spin < 10'000; ++spin) {
            const auto event = vm_.advance_slice(32);
            if (!event || event->kind == nvm::Event::Kind::Poll) continue;
            if (event->kind == nvm::Event::Kind::Waiting) {
                check(!event->timer && count_ == 2 && vm_.peak_pending_requests() == 2 &&
                      issued_[0].receipt.origin.scope != issued_[1].receipt.origin.scope,
                      "both genuine ordinary HostWaits did not overlap in distinct scopes");
                return issued_;
            }
            check(event->kind == nvm::Event::Kind::HostRequest && event->overlapping && !event->started &&
                  event->request.import == 0 && event->request.arguments.size() == 1 && !event->request.callbacks &&
                  event->request.arguments[0].bytes.empty() && event->request.arguments[0].elements.empty() && count_ < 2,
                  "fixture left its genuine ordinary async host profile");
            const auto exact = parked(vm_, event->task, event->request.sequence);
            last_origin_ = exact;
            const auto receipt = transcript_.issue(exact, event->tick, event->request.arguments[0].bits);
            issued_[count_++] = {receipt, event->request};
        }
        throw std::runtime_error("ordinary host requests did not park in finite steps");
    }
    void prepare(Transcript::Receipt receipt, std::optional<std::uint64_t> captured_at) {
        const auto exact = parked(vm_, receipt.origin.task, receipt.origin.sequence);
        const auto sample = transcript_.prepare_terminal(receipt, exact, vm_.tick(), captured_at);
        check(sample > 0, "successful virtual answer did not carry the confirmed sample");
    }
    void settle(Transcript::Receipt receipt, std::optional<std::uint64_t> captured_at,
                const nvm::HostCompletion& completion = nvm::HostCompletion::ok()) {
        prepare(receipt, captured_at);
        // The same canonical delivery in record and in replay. No call
        // through native provider lookup and no managed pointer crosses it.
        vm_.deliver(receipt.origin.sequence, completion);
        check(!parked(vm_, receipt.origin.task, receipt.origin.sequence).scope, "delivery did not consume exact VM wait");
        transcript_.publish_terminal(receipt);
        ++delivered_;
    }
    void next_wait_or_exit(bool should_finish) {
        for (unsigned spin = 0; spin < 10'000; ++spin) {
            const auto event = vm_.advance_slice(32);
            if (!event || event->kind == nvm::Event::Kind::Poll) continue;
            if (should_finish) {
                check(event->kind == nvm::Event::Kind::Completed && !event->status && delivered_ == 2,
                      "ordinary async guest did not achieve both real joins");
                transcript_.finish(static_cast<std::uint32_t>(event->status));
            } else {
                check(event->kind == nvm::Event::Kind::Waiting && !event->timer,
                      "guest did not still wait for its independently parked peer");
            }
            return;
        }
        throw std::runtime_error("ordinary host run did not make finite progress");
    }
    bool intact() const {
        for (std::size_t i = 0; i < count_; ++i) {
            const auto& origin = issued_[i].receipt.origin;
            if (parked(vm_, origin.task, origin.sequence) != origin) return false;
        }
        return last_origin_.scope != 0 && parked(vm_, last_origin_.task, last_origin_.sequence) == last_origin_;
    }
    std::uint64_t tick() const { return vm_.tick(); }
private:
    Transcript& transcript_;
    nvm::Execution vm_;
    std::array<Issued, 2> issued_{};
    Transcript::Origin last_origin_{};
    std::size_t count_ = 0;
    unsigned delivered_ = 0;
};

template<class F> void must_refuse(F f) {
    try { f(); } catch (const pt::InvalidCapture&) { return; }
    throw std::runtime_error("invalid host transcript was accepted");
}

bool success(const nvm::HostCompletion& c) {
    return c.success && !c.exit_status && c.value == nvm::HostValue{};
}

void capture(const nvr::Image& image, Transcript& transcript, nvm::HostService& service,
             bool staged, End expected = End::Normal) {
    OwnedRun run(image, transcript);
    unsigned actual_begins = 0;
    try {
        const auto cohort = run.park_both();
        VirtualClock clock;
        nvm::PendingRequests pending(clock, nvm::IoBackend::Poll);
        for (auto issuer : cohort) {
            issuer.copy.now = clock.now();
            ++actual_begins;
            auto started = service.begin(issuer.copy);
            if (!std::holds_alternative<nvm::PendingOperation>(started)) {
                transcript.abandon();
                throw pt::InvalidCapture("actual provider did not start a supported pending operation");
            }
            pending.add(issuer.copy.sequence, std::move(started), false);
        }
        check(pending.size() == 2 && pending.poll().empty() && run.intact(),
              "real provider did not retain both not-yet-ready copied operations");
        if (expected == End::Abandon) {
            // Live VM and PendingRequests still contain both outstanding
            // operations: neither a fabricated terminal nor an exported prefix.
            must_refuse([&] { transcript.finish(0); });
            check(run.intact(), "abandonment changed managed waits");
            return;
        }
        std::deque<std::pair<std::uint64_t, nvm::PendingRequests::Done>> ready;
        for (unsigned i = 0; i < 2; ++i) {
            if (ready.empty()) {
                clock.sample = staged && i == 0 ? 13 : 29;
                for (auto completion : pending.poll()) ready.emplace_back(clock.sample, std::move(completion));
            }
            check(!ready.empty(), "actual sleep provider did not answer at approved virtual time");
            auto [sample, done] = std::move(ready.front());
            ready.pop_front();
            const auto found = std::ranges::find_if(cohort, [&](const Issued& r) { return r.copy.sequence == done.sequence; });
            check(found != cohort.end() && !done.cancelled && success(done.completion),
                  "actual async provider returned an unrepresentable completion");
            auto receipt = found->receipt;
            if (expected == End::Unpublished) {
                run.prepare(receipt, sample);
                must_refuse([&] { transcript.finish(0); });
                check(run.intact(), "prepared but undelivered answer changed either real provider wait");
                return;
            }
            if (expected == End::Stale) ++receipt.generation;
            run.settle(receipt, sample, done.completion);
            run.next_wait_or_exit(i == 1);
        }
        check(expected == End::Normal && pending.empty() && ready.empty(), "unexpected live terminal");
    } catch (const pt::InvalidCapture&) {
        check(expected == End::Refuse || expected == End::Denied || expected == End::Stale,
              "unexpected capture refusal");
        check(transcript.state() == pt::State::incomplete && run.intact() &&
              actual_begins == (expected == End::Refuse ? 0 : (expected == End::Denied ? 1 : 2)),
              "refusal after escaped provider access or partial VM wake");
    }
}

std::array<std::uint64_t, 2> replay(const nvr::Image& image, Transcript& transcript, bool abort = false) {
    OwnedRun run(image, transcript);
    std::array<std::uint64_t, 2> order{};
    try {
        (void)run.park_both();
        for (unsigned i = 0; i < 2; ++i) {
            const auto next = transcript.next_replay_terminal(run.tick());
            order[i] = next.origin.sequence;
            run.settle(next, std::nullopt);
            run.next_wait_or_exit(i == 1);
        }
        check(!abort, "changed terminal receipt was committed");
    } catch (const pt::InvalidCapture&) {
        check(abort && transcript.state() == pt::State::incomplete && run.intact(),
              "divergence changed authoritative parked receipts before refusal");
    }
    return order;
}

std::vector<std::uint8_t> seal(const pt::Capture& archive) {
    pt::Journal j(archive.manifest, capacity);
    for (const auto& e : archive.events) {
        auto t = j.reserve();
        check(t && t->commit([&]() noexcept { return e.operation; }), "could not reseal damaged test archive");
    }
    check(j.finish(archive.outcome), "could not close damaged test archive");
    return j.encode();
}

std::array<std::vector<std::uint8_t>, 2> create_archives(const nvr::Image& image, const pt::Manifest& mf) {
    std::array<std::vector<std::uint8_t>, 2> sealed;

    nvm::StringSink output, error;
    nvm::StringSource input("");
    nvm::Capabilities capability;
    capability.clock = true;
    nvm::HostRegistry registry, denied_registry;
    nvm::StandardServices live(output, error, input, capability), denied(output, error, input, {});
    live.register_all(registry);
    denied.register_all(denied_registry);
    auto* service = registry.find("neura.clock.sleep", 1);
    auto* blocked = denied_registry.find("neura.clock.sleep", 1);
    check(service && blocked && service->overlapping() && !service->cancellable(), "unexpected normal async service contract");

    for (std::size_t short_of_pair : {0u, 1u, 2u, 3u}) {
        Transcript short_capture(mf, short_of_pair);
        capture(image, short_capture, *service, true, End::Refuse);
        must_refuse([&] { (void)short_capture.encode(); });
    }
    for (const auto mode : {End::Abandon, End::Denied, End::Stale, End::Unpublished}) {
        Transcript broken(mf, capacity);
        capture(image, broken, mode == End::Denied ? *blocked : *service, true, mode);
        must_refuse([&] { (void)broken.encode(); });
    }

    for (const bool staged : {true, false}) {
        Transcript original(mf, capacity);
        capture(image, original, *service, staged);
        sealed[staged ? 0 : 1] = original.encode();
    }
    return sealed;
}

void verify(const nvr::Image& image, const pt::Manifest& mf) {
    // Even the test owner destroys its capture provider registry and every
    // pending timer before creating any replay run.
    const auto sealed = create_archives(image, mf);
    for (const bool staged : {true, false}) {
        const auto& bytes = sealed[staged ? 0 : 1];
        const auto archived = pt::decode(bytes, mf, capacity);
        check(archived.events.size() == 4 && archived.events[0].operation.kind == pt::Kind::intent &&
              archived.events[1].operation.kind == pt::Kind::intent &&
              archived.events[2].operation.kind == pt::Kind::answer && archived.events[3].operation.kind == pt::Kind::answer,
              "two real asynchronous intents and their exact terminals were not archived");
        // Replay takes no provider argument; no service probes, callbacks or
        // timers are available to it. The transcript decides the order.
        Transcript restored(bytes, mf, capacity);
        const auto order = replay(image, restored);
        check(order == (staged ? std::array<std::uint64_t, 2>{1, 0} : std::array<std::uint64_t, 2>{0, 1}),
              "recorded order was not decisive across the two genuine provider schedules");
        for (unsigned mutation = 0; mutation < 6; ++mutation) {
            auto altered = archived;
            auto& first = altered.events.at(2).operation;
            switch (mutation) {
            case 0: ++first.input; break; // stale receipt generation at the exact task/seq/scope
            case 1: first.result = 1; break; // no sleep legally became ready this early
            case 2: ++first.object; break;
            case 3: ++first.task; break;
            case 4: altered.events.erase(altered.events.begin() + 2, altered.events.end()); break;
            case 5: ++first.site; break;
            }
            Transcript invalid(seal(altered), mf, capacity);
            (void)replay(image, invalid, true);
            must_refuse([&] { (void)invalid.encode(); });
        }
    }
    std::cout << "real_async_waits_per_case=2 completed_out_of_order=1 simultaneous_ready_case=1 "
                 "replays_without_provider_dispatch=2 stale_or_malformed_replays=12 short_credit_no_begins=4 "
                 "abandoned_failed_stale_or_undelivered_captures=4 h1_composition=unqualified m6=not-qualified\n";
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 2, "expected compiled ordinary async SDK fixture");
    std::ifstream file(argv[1], std::ios::binary);
    check(file.good(), "missing local ordinary async fixture");
    const std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(file)), {});
    const auto image = nvr::load(data);
    validate(image);
    verify(image, manifest(data));
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
