#include "nvm/driver.hpp"
#include "nvm/parallel_trace_async_host.hpp"
#include "nvm/providers.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>

namespace {
using namespace neura;
namespace pt = nvm::parallel_trace;
using Stream = pt::ObservableChannelStream;
using Transcript = pt::AsyncHostTranscript;
using Step = nvm::ObservableEvent::Kind;
constexpr auto policy = Stream::Policy::ScopedCancellableAsyncCheckpoint;
constexpr std::size_t capacity = 12;
constexpr std::uint64_t due = 20;
const std::vector<std::uint8_t> cancellable_mode{2};
const std::array<std::string, 2> args{"already ready when cancellation is probed", "exactly ready at expiry"};
constexpr std::array<std::uint64_t, 3> durations{29, 13, 20};

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
template<class F> void refuse(F f) {
    try { f(); } catch (const pt::InvalidCapture&) { return; }
    throw std::runtime_error("rejected or abandoned host race could be exported");
}
nvm::RunLimits limits(Stream& stream) {
    nvm::RunLimits out;
    out.tier = 0;
    out.jit = jit::Mode::Off;
    out.tier_check_off = "bounded cancellable sleep-v2 scope race";
    out.max_steps = 100'000;
    out.task_quantum = 1;
    out.host_modes = &cancellable_mode;
    out.host_scope_tracking = true;
    out.observable_stream = &stream;
    return out;
}
pt::Manifest manifest(std::span<const std::uint8_t> image, unsigned scenario) {
    util::Sha256 hash;
    hash.update("one sleep-v2 host choice v1; starts at virtual0; expiry20; same-build q1 steps100000");
    hash.update(std::array{static_cast<std::uint8_t>(scenario)});
    hash.update(image);
    return hash.finish();
}

class Clock final : public nvm::TaskClock {
public:
    std::int64_t now() override { return sample; }
    void wait_until(std::int64_t) override { throw std::logic_error("bounded host race performed a real wait"); }
    bool virtual_time() const override { return true; }
    std::int64_t sample = 0;
};

struct Cut {
    std::optional<nvm::Execution::ObservableHostWaitDebug> host;
    std::optional<nvm::Execution::ObservableDeadlineDebug> deadline;
    std::vector<std::pair<std::uint64_t, nvm::Execution::ObservableReceiverDebug>> independent;
    bool operator==(const Cut&) const = default;
};
Cut cut(const nvm::Execution& vm, Transcript::Origin origin) {
    Cut out{vm.observable_host_wait_debug(origin.task, origin.sequence), vm.observable_deadline_debug(), {}};
    for (const auto& t : vm.debug_snapshot().threads)
        if (const auto r = vm.observable_receiver_debug(t.id)) out.independent.emplace_back(t.id, *r);
    return out;
}

enum class End { Complete, RefuseExpiry, BeforeNotice, LateConflict, Duplicate, Abandon };
void drive(const nvr::Image& image, Stream& stream, unsigned scenario, nvm::HostService* provider, End expected = End::Complete) {
    const bool ready = scenario != 0;
    nvm::Execution vm(image, std::span(args).first(scenario), limits(stream));
    auto& ledger = stream.async_host();
    std::optional<Transcript::Receipt> receipt;
    Clock clock;
    std::optional<nvm::PendingRequests> pending;
    if (provider) pending.emplace(clock, nvm::IoBackend::Poll);
    bool waiting = false;
    for (unsigned n = 0; n < 10'000; ++n) {
        const auto event = vm.advance_slice(32);
        if (!event || event->kind == nvm::Event::Kind::Poll) continue;
        if (event->kind == nvm::Event::Kind::Waiting) {
            check(receipt && event->timer && event->deadline == due && vm.peak_pending_requests() == 1,
                  "actual cancellable HostWait and scope deadline did not overlap");
            waiting = true;
            break;
        }
        check(event->kind == nvm::Event::Kind::HostRequest && event->overlapping && !event->started &&
              !receipt && event->request.arguments.size() == 1 && !event->request.callbacks, "unexpected host submission");
        const auto& r = event->request;
        const auto scope = vm.scoped_host_request_scope(event->task, r.sequence);
        check(r.arguments.front().bits == durations.at(scenario), "wrong timing arm in actual provider request");
        receipt = ledger.issue({event->task, scope, r.sequence}, event->tick, r.arguments.front().bits);
        if (provider) {
            auto operation = provider->begin(r); // copied request starts at time zero in this strict profile
            const auto* pending_op = std::get_if<nvm::PendingOperation>(&operation);
            check(pending_op && pending_op->deadline == static_cast<std::int64_t>(durations.at(scenario)), "maintained v2 sleep did not start real cancellable wait");
            pending->add(r.sequence, std::move(operation), true);
            check(pending->poll().empty(), "maintained sleep finished before its deadline");
        }
    }
    check(waiting && receipt, "never reached the authentic bounded host race");
    const auto origin = receipt->origin;
    const auto before = cut(vm, origin);
    check(before.host && before.deadline && before.host->scope == before.deadline->scope &&
          before.deadline->linked && !before.host->scope_cancelled && !before.host->cancel_sent &&
          !before.host->cancellation_queued && before.independent.size() == 1 &&
          before.independent.front().second.scope != before.host->scope &&
          !before.independent.front().second.cancelled, "missing exact initial host/scope/peer registrations");
    check(vm.advance_clock(due - 1) == 0 && cut(vm, origin) == before, "before-due clock changed anything");

    try {
        check(vm.advance_clock(due) == 1 && expected != End::RefuseExpiry, "scope host cancellation was not authorized exactly once");
    } catch (const pt::InvalidCapture&) {
        check(expected == End::RefuseExpiry && stream.failed() && cut(vm, origin) == before &&
              vm.scoped_host_request_scope(origin.task, origin.sequence) == origin.scope,
              "wrong expiry or terminal suffix altered original queues, pending host receipt or scope flags");
        return;
    }
    const auto cancelled = cut(vm, origin);
    check(!cancelled.deadline && cancelled.independent == before.independent && cancelled.host &&
          cancelled.host->scope_cancelled && cancelled.host->cancel_sent && cancelled.host->cancellation_queued &&
          !vm.scoped_host_request_scope(origin.task, origin.sequence),
          "genuine expiry failed to enqueue a single exact cancellation or affected its independent peer");

    const auto correct_reply = [&] {
        return ready ? nvm::HostCompletion::ok() : nvm::HostCompletion::failed({nvm::host_error::cancelled, {}, {}});
    };
    if (expected == End::BeforeNotice) {
        try { vm.deliver(origin.sequence, correct_reply()); }
        catch (const std::invalid_argument&) {
            check(stream.failed() && cut(vm, origin) == cancelled, "provider completion overtook actual VM cancellation notice");
            return;
        }
        throw std::runtime_error("ordinary host completion passed before consuming the real notice");
    }
    const auto notice = vm.advance();
    check(notice.kind == nvm::Event::Kind::Cancel && notice.sequence == origin.sequence,
          "canonical VM cancellation notice was not routed exactly once");
    const auto noticed = cut(vm, origin);
    auto want = cancelled;
    want.host->cancellation_queued = false;
    check(noticed == want, "consuming one cancel notice changed the host wait or peer");
    if (expected == End::Abandon) return;

    nvm::HostCompletion completed;
    if (pending) {
        clock.sample = due;
        pending->cancel(origin.sequence);
        const auto settled = pending->poll();
        check(settled.size() == 1 && settled.front().sequence == origin.sequence && settled.front().cancelled && pending->empty(),
              "maintained provider did not produce one real terminal on cancel");
        completed = settled.front().completion;
        const auto checked = correct_reply();
        check(completed.success == checked.success && completed.value == checked.value && !completed.exit_status,
              "actual maintained provider disagreed with its same-sample success/error-15 choice");
    } else {
        const auto next = ledger.next_replay_terminal(notice.tick);
        check(next == *receipt, "replay chose another parked request");
    }
    check(ledger.prepare_terminal(*receipt, origin, notice.tick,
            pending ? std::optional<std::uint64_t>(due) : std::nullopt, pending && !completed.success) == due &&
          stream.prepared_async_cancelled() == !ready, "typed terminal did not match the authorized choice");
    if (!pending) {
        completed = stream.prepared_async_cancelled() ? nvm::HostCompletion::failed({nvm::host_error::cancelled, {}, {}})
                                                      : nvm::HostCompletion::ok();
    }
    try {
        if (expected == End::LateConflict) {
            vm.deliver(origin.sequence, ready ? nvm::HostCompletion::failed({nvm::host_error::cancelled, {}, {}})
                                              : nvm::HostCompletion::ok());
        } else {
            vm.deliver(origin.sequence, completed);
        }
    } catch (const std::invalid_argument&) {
        check(expected == End::LateConflict && stream.failed() && cut(vm, origin) == noticed,
              "conflicting late completion consumed the original parked request");
        return;
    }
    const auto delivered = cut(vm, origin);
    check(expected != End::LateConflict && !delivered.host && delivered.independent == noticed.independent,
          "canonical delivery did not consume just one host registration");
    if (expected == End::Duplicate) {
        try { vm.deliver(origin.sequence, completed); }
        catch (const std::invalid_argument&) {
            check(stream.failed() && cut(vm, origin) == delivered, "duplicate terminal changed independent queue state");
            return;
        }
        throw std::runtime_error("duplicate native terminal consumed a stale request");
    }
    for (unsigned n = 0; n < 10'000; ++n) {
        if (const auto event = vm.advance_slice(32)) {
            check(event->kind == nvm::Event::Kind::Completed && event->status == 0 && stream.state() == pt::State::complete,
                  "VM did not see exact typed result and independent peer payload");
            return;
        }
    }
    throw std::runtime_error("strict cancelled-host run exceeded its bound");
}

std::vector<std::uint8_t> seal(const pt::Capture& c) {
    pt::Journal out(c.manifest, capacity);
    for (const auto& row : c.events) {
        auto t = out.reserve();
        check(t && t->commit([&]() noexcept { return row.operation; }), "could not seal negative race fixture");
    }
    check(out.finish(c.outcome), "could not complete negative race fixture");
    return out.encode();
}

std::vector<std::uint8_t> capture(const nvr::Image& image, const pt::Manifest& mf, unsigned scenario) {
    nvm::StringSink buffer;
    nvm::StringSource input("");
    nvm::Capabilities caps;
    caps.clock = true;
    nvm::StandardServices live(buffer, buffer, input, caps);
    nvm::HostRegistry registry;
    live.register_all(registry);
    auto* provider = registry.find("neura.clock.sleep", 2);
    check(provider && provider->overlapping() && provider->cancellable(), "maintained sleep v2 provider missing");
    for (const auto failure : {End::BeforeNotice, End::LateConflict, End::Duplicate, End::Abandon}) {
        Stream blocked(mf, capacity, policy);
        drive(image, blocked, scenario, provider, failure);
        check(blocked.failed(), "wrong native completion did not permanently close the stream");
        refuse([&] { (void)blocked.encode(); });
    }
    // Three earlier commits and one held terminal credit; exactly one free
    // credit for the two-record expiry transaction.
    Stream short_group(mf, 5, policy);
    drive(image, short_group, scenario, provider, End::RefuseExpiry);
    refuse([&] { (void)short_group.encode(); });
    Stream capture(mf, capacity, policy);
    drive(image, capture, scenario, provider);
    return capture.encode();
}

void verify(const nvr::Image& image, std::span<const std::uint8_t> raw) {
    for (unsigned scenario : {0u, 1u, 2u}) {
        const bool ready = scenario != 0;
        const auto mf = manifest(raw, scenario);
        const auto archive = capture(image, mf, scenario); // provider and associated pending capability are gone now
        const auto c = pt::decode(archive, mf, capacity);
        const auto phase = [&](Step what) {
            const auto row = std::ranges::find_if(c.events, [&](const auto& e) {
                return e.operation.kind == pt::Kind::observable_commit && e.operation.phase == static_cast<unsigned>(what);
            });
            check(row != c.events.end(), "missing authoritative compound host race operation");
            return static_cast<std::size_t>(row - c.events.begin());
        };
        const auto expiry = phase(Step::ScopeDeadlineExpire);
        const auto choice = phase(Step::ScopeHostCancelChoice);
        check(c.events.size() == 7 && choice == expiry + 1 && c.events[choice + 1].operation.kind == pt::Kind::answer &&
              c.events[choice + 1].operation.result == ((due << 1) | static_cast<std::uint64_t>(!ready)) &&
              c.events[choice].operation.result == static_cast<std::uint64_t>(!ready),
              "deadline, causal host choice and known terminal were not contiguous in the one archive");
        Stream replay(archive, mf, capacity, policy);
        drive(image, replay, scenario, nullptr);
        for (unsigned edit = 0; edit < 8; ++edit) {
            auto bad = c;
            if (edit == 0) ++bad.events[choice].operation.occurrence;
            else if (edit == 1) bad.events[choice].operation.result ^= 1;
            else if (edit == 2) bad.events[choice + 1].operation.result ^= 1;
            else if (edit == 3) bad.events.erase(bad.events.begin() + choice + 1);
            else if (edit == 4) std::swap(bad.events[choice], bad.events[choice + 1]);
            else if (edit == 5) ++bad.events[expiry].operation.result;
            else {
                const auto duplicate = bad.events[edit == 6 ? choice : choice + 1];
                bad.events.insert(bad.events.begin() + (edit == 6 ? choice + 1 : choice + 2), duplicate);
            }
            Stream refused(seal(bad), mf, capacity, policy);
            drive(image, refused, scenario, nullptr, End::RefuseExpiry);
            refuse([&] { (void)refused.encode(); });
        }
    }
    std::cout << "maintained_cancel_error15=1 maintained_ready_success=2 incl_exact_time_tie=1 real_cancel_notice_each=1 "
                 "providerless_replays=3 altered_suffixes_before_mutation=24 short_capacity_preserved_queues=3 "
                 "early_conflicting_duplicate_or_abandoned_native=12 h1_combination=unsupported m6=not-qualified\n";
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 2, "expected compiled cancellable-host SDK fixture");
    std::ifstream file(argv[1], std::ios::binary);
    check(file.good(), "missing actual cancellable host fixture");
    const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(file)), {});
    verify(nvr::load(raw), raw);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
