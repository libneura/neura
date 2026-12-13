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
using Transcript = pt::AsyncHostTranscript;
using Stream = pt::ObservableChannelStream;
using Step = nvm::ObservableEvent::Kind;
constexpr auto policy = Stream::Policy::ScopedAsyncCheckpoint;
constexpr std::size_t capacity = 12;
const std::vector<std::uint8_t> modes{1};

void check(bool ok, const char* reason) { if (!ok) throw std::runtime_error(reason); }

class Clock final : public nvm::TaskClock {
public:
    std::int64_t now() override { return time; }
    void wait_until(std::int64_t) override { throw std::logic_error("unexpected wait on clock"); }
    bool virtual_time() const override { return true; }
    std::int64_t time = 0;
};

nvm::RunLimits limits(Stream& stream) {
    nvm::RunLimits out;
    out.tier = 0;
    out.jit = jit::Mode::Off;
    out.tier_check_off = "private ordinary async scope transcript";
    out.max_steps = 100'000;
    out.task_quantum = 1;
    out.host_modes = &modes;
    out.host_scope_tracking = true;
    out.observable_stream = &stream;
    return out;
}
pt::Manifest manifest(std::span<const std::uint8_t> raw) {
    util::Sha256 h;
    h.update("mixed ordinary sleep-v1 and independent scope expiry v1; same-build q1 steps100000; samples 13 20 29");
    h.update(raw);
    return h.finish();
}

struct Route {
    Transcript::Receipt receipt;
    nvm::HostRequest copied;
};
struct Snapshot {
    std::array<std::uint64_t, 2> host_scopes{};
    std::vector<std::pair<std::uint64_t, nvm::Execution::ObservableReceiverDebug>> receivers;
    std::optional<nvm::Execution::ObservableDeadlineDebug> deadline;
    bool operator==(const Snapshot&) const = default;
};
Snapshot snapshot(const nvm::Execution& run, std::span<const Route> callbacks) {
    Snapshot out;
    out.deadline = run.observable_deadline_debug();
    for (std::size_t i = 0; i < callbacks.size(); ++i) {
        const auto origin = callbacks[i].receipt.origin;
        out.host_scopes[i] = run.scoped_host_request_scope(origin.task, origin.sequence);
    }
    for (const auto& task : run.debug_snapshot().threads)
        if (auto receiver = run.observable_receiver_debug(task.id)) out.receivers.emplace_back(task.id, *receiver);
    std::ranges::sort(out.receivers, {}, &decltype(out.receivers)::value_type::first);
    return out;
}

template<class F> void archive_refused(F f) {
    try { f(); } catch (const pt::InvalidCapture&) { return; }
    throw std::runtime_error("mixed archive unexpectedly exportable");
}

enum class End { Normal, WrongNative, WrongShape, WrongReplayHost, WrongExpiry, Interrupted, Overtake, RegressClock };
void drive(const nvr::Image& image, Stream& stream, nvm::HostService* provider, End outcome = End::Normal) {
    auto& ledger = stream.async_host();
    nvm::Execution run(image, {}, limits(stream));
    std::array<Route, 2> routes{};
    std::size_t count = 0;
    bool blocked = false;
    for (unsigned turn = 0; turn < 10'000; ++turn) {
        const auto event = run.advance_slice(32);
        if (!event || event->kind == nvm::Event::Kind::Poll) continue;
        if (event->kind == nvm::Event::Kind::Waiting) {
            check(event->timer && event->deadline == 20 && count == 2 && run.peak_pending_requests() == 2,
                  "timer and two real HostWaits did not overlap");
            blocked = true;
            break;
        }
        check(event->kind == nvm::Event::Kind::HostRequest && event->overlapping && !event->started &&
              count < 2 && event->request.arguments.size() == 1 && !event->request.callbacks,
              "mixed fixture exposed an unexpected effect");
        const auto request = event->request.sequence;
        const Transcript::Origin origin{event->task, run.scoped_host_request_scope(event->task, request), request};
        const auto receipt = ledger.issue(origin, event->tick, event->request.arguments[0].bits);
        routes[count++] = {receipt, event->request};
    }
    check(blocked, "mixed fixture did not reach its bounded host/time wait");
    const auto before = snapshot(run, routes);
    check(before.deadline && before.deadline->linked && before.receivers.size() == 1 && before.host_scopes[0] &&
          before.host_scopes[1] && before.host_scopes[0] != before.deadline->scope &&
          before.host_scopes[1] != before.deadline->scope && !before.receivers.front().second.cancelled,
          "actual timed receiver and host waits were not concurrently independent");

    Clock clock;
    std::optional<nvm::PendingRequests> pending;
    if (provider) {
        pending.emplace(clock, nvm::IoBackend::Poll);
        for (const auto& route : routes) {
            auto started = provider->begin(route.copied);
            check(std::holds_alternative<nvm::PendingOperation>(started), "native clock did not return a real pending operation");
            pending->add(route.copied.sequence, std::move(started), false);
        }
        check(pending->size() == 2 && pending->poll().empty(), "real provider answered before either virtual sample");
    }

    const auto next = [&](unsigned expected, std::int64_t sample) {
        Transcript::Receipt selected;
        nvm::HostCompletion completion;
        if (pending) {
            clock.time = sample;
            const auto ready = pending->poll();
            check(ready.size() == 1 && ready.front().sequence == expected && !ready.front().cancelled &&
                  ready.front().completion.success && !ready.front().completion.exit_status &&
                  ready.front().completion.value == nvm::HostValue{}, "wrong actual ordinary provider answer");
            completion = ready.front().completion;
            selected = routes.at(ready.front().sequence).receipt;
        } else {
            selected = ledger.next_replay_terminal(run.tick());
        }
        const auto origin = selected.origin;
        const auto ready_sample = ledger.prepare_terminal(selected,
            {origin.task, run.scoped_host_request_scope(origin.task, origin.sequence), origin.sequence},
            run.tick(), pending ? std::optional<std::uint64_t>(sample) : std::nullopt);
        if (pending) check(ready_sample == static_cast<std::uint64_t>(sample), "mixed capture did not retain the actual virtual sample");
        return std::pair{selected, std::move(completion)};
    };

    try {
        auto [early, answer] = next(1, 13);
        if (outcome == End::Interrupted) return; // Outstanding real provider and timer; destructor abandons all credits.
        if (outcome == End::Overtake) (void)run.advance_clock(20);
        if (outcome == End::WrongShape) answer.value.bytes = "not void";
        run.deliver(outcome == End::WrongNative ? 0 : early.origin.sequence, answer);
        check(outcome == End::Normal || outcome == End::WrongExpiry || outcome == End::RegressClock,
              "invalid delivery escaped the exact wrapper");
    } catch (const pt::InvalidCapture&) {
        check(outcome == End::WrongReplayHost && snapshot(run, routes) == before && stream.failed(),
              "wrong archived order altered the real pending map or timed receiver");
        return;
    } catch (const std::invalid_argument&) {
        check((outcome == End::WrongNative || outcome == End::WrongShape || outcome == End::Overtake ||
               outcome == End::WrongReplayHost) &&
              snapshot(run, routes) == before && stream.failed(),
              "wrong native completion changed an actual pending request, deadline or queue");
        return;
    }

    const auto expiry_cut = snapshot(run, routes);
    check(expiry_cut.host_scopes == std::array<std::uint64_t, 2>{before.host_scopes[0], 0} &&
          expiry_cut.deadline == before.deadline && expiry_cut.receivers == before.receivers,
          "early completion did not consume just its exact VM registration");
    check(run.advance_clock(19) == 0 && snapshot(run, routes) == expiry_cut,
          "pre-deadline sample altered the pending cut");
    try {
        check(run.advance_clock(outcome == End::RegressClock ? 30 : 20) == 1 &&
              (outcome == End::Normal || outcome == End::RegressClock),
              "expected exactly one authorized expiry");
    } catch (const pt::InvalidCapture&) {
        check(outcome == End::WrongExpiry && snapshot(run, routes) == expiry_cut && stream.failed(),
              "refused compound expiry changed real timer, waiter or independent host state");
        return;
    }
    const auto after = snapshot(run, routes);
    check(!after.deadline && after.receivers.empty() && after.host_scopes == expiry_cut.host_scopes,
          "observed expiry touched the independent parked host request");
    try {
        auto [late, completion] = next(0, 29);
        check(outcome != End::RegressClock, "host sample moved backwards across committed virtual expiry");
        run.deliver(late.origin.sequence, completion);
    } catch (const pt::InvalidCapture&) {
        check(outcome == End::RegressClock && stream.failed() && snapshot(run, routes) == after,
              "host sample preceding committed scope time changed the late VM wait");
        return;
    }
    check(snapshot(run, routes).host_scopes == std::array<std::uint64_t, 2>{0, 0} && (!pending || pending->empty()),
          "late exact receipt did not finalize the genuine async lifecycle");
    for (unsigned turn = 0; turn < 10'000; ++turn) {
        if (const auto event = run.advance_slice(32)) {
            check(event->kind == nvm::Event::Kind::Completed && event->status == 0 && stream.state() == pt::State::complete,
                  "normal mixed VM terminal did not seal one archive");
            return;
        }
    }
    throw std::runtime_error("mixed VM did not complete authentic joins");
}

std::vector<std::uint8_t> seal(const pt::Capture& archived) {
    pt::Journal builder(archived.manifest, capacity);
    for (const auto& row : archived.events) {
        auto credit = builder.reserve();
        check(credit && credit->commit([&]() noexcept { return row.operation; }), "cannot reseal negative mixed archive");
    }
    check(builder.finish(archived.outcome), "cannot finish negative mixed archive");
    return builder.encode();
}

std::vector<std::uint8_t> capture(const nvr::Image& image, const pt::Manifest& mf) {
    nvm::StringSource input("");
    nvm::StringSink out, err;
    nvm::Capabilities enabled;
    enabled.clock = true;
    nvm::StandardServices native(out, err, input, enabled);
    nvm::HostRegistry registry;
    native.register_all(registry);
    auto* sleep = registry.find("neura.clock.sleep", 1);
    check(sleep && sleep->overlapping() && !sleep->cancellable(), "standard provider is not ordinary sleep v1");
    for (auto bad : {End::WrongNative, End::WrongShape, End::Interrupted, End::Overtake, End::RegressClock}) {
        Stream refused(mf, capacity, policy);
        drive(image, refused, sleep, bad);
        check(refused.failed(), "native wrong completion or abandoned capture didn't close");
        archive_refused([&] { (void)refused.encode(); });
    }
    // Five events committed before expiry and one terminal still reserved.
    // Permit the expiry itself to reserve, but not its required cancel suffix.
    Stream short_expiry(mf, 7, policy);
    drive(image, short_expiry, sleep, End::WrongExpiry);
    archive_refused([&] { (void)short_expiry.encode(); });
    Stream stream(mf, capacity, policy);
    drive(image, stream, sleep);
    return stream.encode();
}

void verify(const nvr::Image& image, const pt::Manifest& mf) {
    for (bool with_scope : {true, false}) {
        Stream incompatible(mf, capacity, policy);
        auto opts = limits(incompatible);
        const std::vector<std::uint8_t> cancel_mode{2};
        if (with_scope) opts.host_modes = &cancel_mode;
        else opts.host_scope_tracking = false;
        bool rejected = false;
        try { nvm::Execution invalid(image, {}, opts); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected && incompatible.state() == pt::State::open, "unapproved mixed host admission attached a stream");
    }
    const auto bytes = capture(image, mf); // capture provider capability is destroyed here
    const auto archived = pt::decode(bytes, mf, capacity);
    const auto find = [&](pt::Kind kind, unsigned phase, std::uint64_t oid) {
        const auto found = std::ranges::find_if(archived.events, [&](const auto& e) {
            return e.operation.kind == kind && e.operation.phase == phase && e.operation.occurrence == oid;
        });
        check(found != archived.events.end(), "missing mixed commit phase");
        return static_cast<std::size_t>(found - archived.events.begin());
    };
    const auto early = find(pt::Kind::answer, 1, 1);
    const auto late = find(pt::Kind::answer, 1, 0);
    const auto expiry = find(pt::Kind::observable_commit, static_cast<unsigned>(Step::ScopeDeadlineExpire), 1);
    check(archived.events.size() == 8 && early < expiry && expiry + 1 < late,
          "the real host/expiry outcomes did not occupy one exact journal order");
    Stream replay(bytes, mf, capacity, policy);
    drive(image, replay, nullptr);
    for (unsigned mutation = 0; mutation < 5; ++mutation) {
        auto bad = archived;
        if (mutation == 0) std::swap(bad.events[early], bad.events[late]);
        else if (mutation == 1) ++bad.events[early].operation.input;
        else if (mutation == 2) ++bad.events[early].operation.object;
        else if (mutation == 3) ++bad.events[expiry].operation.result;
        else bad.events.erase(bad.events.begin() + expiry + 1);
        Stream wrong(seal(bad), mf, capacity, policy);
        drive(image, wrong, nullptr, mutation < 3 ? End::WrongReplayHost : End::WrongExpiry);
        archive_refused([&] { (void)wrong.encode(); });
    }
    std::cout << "shared_journal_records=8 actual_host_waits=2 distinct_scope_expiry=1 providerless_replays=1 "
                 "wrong_native_sequence_or_shape=2 aborted_or_overtaken=2 clock_regression_refused=1 insufficient_compound_credit=1 "
                 "bad_mixed_records_refused=5 invalid_admissions=2 h1_combination=unsupported m6=not-qualified\n";
}
void check_h1_refusal(const nvr::Image& image, const pt::Manifest& mf) {
    Stream incompatible(mf, capacity, policy);
    bool rejected = false;
    try { nvm::Execution invalid(image, {}, limits(incompatible)); }
    catch (const std::invalid_argument& e) {
        rejected = std::string_view(e.what()) == "observable stream cannot combine with persistent HostWait custody";
    }
    check(rejected && incompatible.state() == pt::State::open, "mutually-exclusive H1 mode attached a mixed stream");
    std::cout << "persistent_h1_mixed_refused_before_attach=1\n";
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 2 || (argc == 3 && std::string_view(argv[2]) == "--h1-refusal"), "expected bytecode for mixed async scope fixture");
    std::ifstream file(argv[1], std::ios::binary);
    check(file.good(), "missing mixed async scope fixture");
    const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(file)), {});
    const auto image = nvr::load(raw);
    if (argc == 3) check_h1_refusal(image, manifest(raw));
    else verify(image, manifest(raw));
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
