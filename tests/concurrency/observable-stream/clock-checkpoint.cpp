#include "nvm/machine.hpp"
#include "nvm/parallel_trace.hpp"
#include "nvm/providers.hpp"
#include "nvm/trace.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <limits>

namespace {
using namespace neura;
namespace pt = nvm::parallel_trace;
using Stream = pt::ObservableChannelStream;
using Step = nvm::ObservableEvent::Kind;
constexpr auto policy = Stream::Policy::ClockCheckpoint;
constexpr std::size_t capacity = 16;
constexpr std::int64_t virtual_deadline = 100;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

pt::Manifest identity(std::span<const std::uint8_t> raw, unsigned argc_profile = 0) {
    util::Sha256 hash;
    hash.update("observable clock checkpoint v1; tier0 host-sync clock-v1; q1 steps100000; virtual deadline100");
    hash.update(std::array{static_cast<std::uint8_t>(argc_profile)});
    hash.update(raw);
    return hash.finish();
}

nvm::RunLimits limits(Stream* stream = nullptr) {
    nvm::RunLimits l;
    l.tier = 0;
    l.jit = jit::Mode::Off;
    l.task_quantum = 1;
    l.max_steps = 100'000;
    l.tier_check_off = "private synchronous clock checkpoint";
    l.observable_stream = stream;
    return l;
}

// Exactly the maintained synchronous clock service; count at its actual
// call site, not inferred from trace records or return values.
class CountedClock final : public nvm::HostService {
public:
    explicit CountedClock(nvm::HostService& clock, bool malformed = false) : clock_(clock), malformed_(malformed) {}
    const nvm::HostSignature& signature() const override { return clock_.signature(); }
    nvm::HostCompletion invoke(const nvm::HostRequest& request) override {
        ++calls;
        check(request.sequence == 0 && request.import == 0 && request.arguments.empty() && !request.callbacks,
              "source did not receive the exact ordinary typed clock request");
        if (malformed_) return nvm::HostCompletion::ok({0, "wrong scalar shape", {}});
        const auto completion = clock_.invoke(request);
        value = completion.value.bits;
        return completion;
    }
    unsigned calls = 0;
    std::uint64_t value = 0;
private:
    nvm::HostService& clock_;
    bool malformed_;
};

class VirtualScheduleClock final : public nvm::TaskClock {
public:
    std::int64_t now() override { return now_; }
    void wait_until(std::int64_t deadline) override { now_ = std::max(deadline, now_); }
    bool virtual_time() const override { return true; }
private:
    std::int64_t now_ = 0;
};

struct Cut {
    std::vector<std::pair<std::uint64_t, nvm::Execution::ObservableReceiverDebug>> receivers;
    std::optional<nvm::Execution::ObservableDeadlineDebug> deadline;
    bool operator==(const Cut&) const = default;
};

Cut cut(const nvm::Execution& run) {
    Cut out;
    out.deadline = run.observable_deadline_debug();
    for (const auto& task : run.debug_snapshot().threads) {
        if (auto info = run.observable_receiver_debug(task.id)) out.receivers.emplace_back(task.id, *info);
    }
    std::ranges::sort(out.receivers, {}, &decltype(out.receivers)::value_type::first);
    return out;
}

enum class End { Complete, RefuseReply, RefuseExpiry, Interrupt };
void drive(const nvr::Image& image, Stream& stream, End expectation = End::Complete) {
    nvm::Execution run(image, {}, limits(&stream));
    Cut original;
    for (unsigned turn = 0; turn < 10'000; ++turn) {
        if (const auto event = run.advance_slice(1)) {
            if (event->kind == nvm::Event::Kind::Trapped) throw std::runtime_error(nvm::describe(event->trap, image));
            check(event->kind == nvm::Event::Kind::Poll, "effect escaped before its checkpoint");
        }
        original = cut(run);
        if (original.receivers.size() == 2 && original.deadline) break;
    }
    check(original.receivers.size() == 2 && original.deadline && original.deadline->linked &&
          !original.deadline->cancelled && original.deadline->deadline == virtual_deadline,
          "scope timeline and both real receivers were not armed before the clock operation");
    const auto refused = [&](const char* reason) {
        check(stream.failed() && cut(run) == original, reason);
        try { (void)run.advance_clock(virtual_deadline); } catch (const std::invalid_argument&) { return; }
        throw std::runtime_error("abandoned checkpoint changed an actual timer");
    };
    try {
        bool waiting = false;
        for (unsigned turn = 0; turn < 10'000; ++turn) {
            if (auto event = run.advance_slice(32)) {
                if (event->kind == nvm::Event::Kind::Poll) continue;
                if (event->kind == nvm::Event::Kind::Trapped) throw std::runtime_error(nvm::describe(event->trap, image));
                check(event->kind == nvm::Event::Kind::Waiting && event->timer &&
                      event->deadline == virtual_deadline, "real host request escaped the private virtualization boundary");
                waiting = true;
                break;
            }
        }
        check(waiting && cut(run) == original, "host completion changed receiver or deadline state");
    } catch (const pt::InvalidCapture&) {
        check(expectation == End::RefuseReply, "unexpected refusal at clock checkpoint");
        refused("refused clock reached actual timer or receiver state");
        return;
    }
    check(expectation != End::RefuseReply, "wrong or short clock checkpoint succeeded");
    if (expectation == End::Interrupt) return; // destructor must seal as incomplete, never success
    check(run.advance_clock(virtual_deadline - 1) == 0 && cut(run) == original, "not-yet-due sample changed state");
    try {
        check(run.advance_clock(virtual_deadline) == 1, "virtual expiry did not commit exactly once");
    } catch (const pt::InvalidCapture&) {
        check(expectation == End::RefuseExpiry, "unexpected refusal at expiry");
        refused("replayed clock caused rejected expiry to cross the physical deadline or queue boundary");
        return;
    }
    check(expectation == End::Complete && !run.observable_deadline_debug() && cut(run).receivers.size() == 1,
          "valid expiry did not leave just the independent peer");
    for (unsigned turn = 0; turn < 10'000; ++turn) {
        if (auto event = run.advance_slice(32)) {
            check(event->kind == nvm::Event::Kind::Completed && !event->status && stream.state() == pt::State::complete,
                  "the guest did not finish its real joins and archived payload handoff");
            return;
        }
    }
    throw std::runtime_error("host checkpoint never terminated");
}

template<class F> void refuse(F f) {
    try { f(); } catch (const pt::InvalidCapture&) { return; }
    throw std::runtime_error("incompatible archive unexpectedly accepted");
}

std::vector<std::uint8_t> read(const std::string& path, std::size_t bound) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    check(file.good() && file.tellg() >= 0 && static_cast<std::uint64_t>(file.tellg()) <= bound, "invalid checkpoint fixture length");
    std::vector<std::uint8_t> raw(static_cast<std::size_t>(file.tellg()));
    file.seekg(0);
    if (!raw.empty()) file.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    check(file.good(), "failed to read bounded checkpoint bytes");
    return raw;
}

std::vector<std::uint8_t> seal(const pt::Capture& c) {
    pt::Journal out(c.manifest, capacity);
    for (const auto& e : c.events) {
        auto t = out.reserve();
        check(t && t->commit([&]() noexcept { return e.operation; }), "cannot reseal shaped negative checkpoint");
    }
    check(out.finish(c.outcome), "cannot seal shaped negative checkpoint");
    return out.encode();
}

std::size_t phase(const pt::Capture& c, Step expected) {
    const auto found = std::ranges::find_if(c.events, [expected](const auto& e) {
        return e.operation.kind == pt::Kind::observable_commit && e.operation.phase == static_cast<unsigned>(expected);
    });
    check(found != c.events.end(), "missing authoritative phase");
    return static_cast<std::size_t>(found - c.events.begin());
}

void capture(const nvr::Image& image, const pt::Manifest& mf, const std::string& file) {
    nvm::StringSink output, error;
    nvm::StringSource input("");
    nvm::Capabilities capabilities;
    capabilities.clock = true;
    nvm::StandardServices sources(output, error, input, capabilities);
    nvm::HostRegistry registry;
    sources.register_all(registry);
    auto* typed = registry.find("neura.clock.monotonic", 1);
    check(typed, "maintained monotonic provider missing from capture registry");

    for (std::size_t budget : {3u, 4u}) {
        CountedClock blocked(*typed);
        Stream short_capture(mf, budget, blocked);
        drive(image, short_capture, End::RefuseReply);
        check(!blocked.calls, "capture accessed its live provider without both credits");
        refuse([&] { (void)short_capture.encode(); });
    }
    CountedClock malformed(*typed, true);
    Stream invalid(mf, capacity, malformed);
    drive(image, invalid, End::RefuseReply);
    check(malformed.calls == 1, "malformed response did not exercise actual typed capture");
    refuse([&] { (void)invalid.encode(); });

    CountedClock killed(*typed);
    Stream interrupted(mf, capacity, killed);
    drive(image, interrupted, End::Interrupt);
    check(interrupted.failed() && killed.calls == 1, "unfinished genuine partial execution did not abandon its checkpoint");
    refuse([&] { (void)interrupted.encode(); });

    VirtualScheduleClock timer;
    const auto legacy = nvm::record(image, {{typed}}, {}, limits(), &timer);
    check(legacy.entries.size() == 1 &&
          nvm::replay(image, legacy, {}, limits()).matches, "default host-plus-deadline legacy trace regressed");
    Stream old(mf, capacity);
    try {
        nvm::Execution rejected(image, {}, limits(&old));
        throw std::runtime_error("old observable policy admitted a real host import");
    } catch (const std::invalid_argument&) {
        check(old.state() == pt::State::open, "old policy attached before rejecting a host import");
    }

    CountedClock live(*typed);
    Stream recorded(mf, capacity, live);
    drive(image, recorded);
    const auto raw = recorded.encode();
    const auto c = pt::decode(raw, mf, capacity);
    check(live.calls == 1 && c.events.at(phase(c, Step::ClockAnswer)).operation.result == live.value &&
          c.events.at(phase(c, Step::HandoffSend)).operation.result == live.value % 97,
          "measured host response did not propagate through the actual guest to its independent peer");
    std::ofstream data(file, std::ios::binary | std::ios::trunc);
    check(data.good(), "could not create mature checkpoint file");
    data.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    data.close();
    check(data.good(), "complete fixture archive was not stored");
    std::cout << "durable_records=" << c.events.size() << " committed_real_clock_calls=1 short_credit_no_live_calls=2 legacy_replay=1"
                 " bad_shape_no_completion=1 interrupted_prefixes_refused=1\n";
}

void replay(const nvr::Image& image, const pt::Manifest& mf, const pt::Manifest& wrong_mf,
            const std::string& file) {
    // No provider, registry, capability lookup, or live deadline clock exists
    // in this process path. Only the two recorded typed clock receipts.
    const auto raw = read(file, 4096);
    Stream restored(raw, mf, capacity, policy);
    const auto archive = pt::decode(raw, mf, capacity);
    drive(image, restored);
    refuse([&] { Stream wrong(raw, wrong_mf, capacity, policy); });
    refuse([&] { Stream truncated{std::span(raw).first(raw.size() - 1), mf, capacity, policy}; });

    const auto intent = phase(archive, Step::ClockIntent);
    const auto answer = phase(archive, Step::ClockAnswer);
    const auto expiry = phase(archive, Step::ScopeDeadlineExpire);
    check(answer == intent + 1 && expiry == answer + 1, "wrong virtual host/timer order");
    for (unsigned mutation = 0; mutation < 7; ++mutation) {
        auto bad = archive;
        switch (mutation) {
        case 0: ++bad.events[intent].operation.occurrence; break;
        case 1: ++bad.events[answer].operation.task; break;
        case 2: bad.events.erase(bad.events.begin() + answer); break;
        case 3: {
            const auto duplicate = bad.events[answer];
            bad.events.insert(bad.events.begin() + answer + 1, duplicate);
            break;
        }
        case 4: std::swap(bad.events[intent], bad.events[answer]); break;
        case 5: ++bad.events[expiry].operation.result; break;
        case 6: ++bad.events[expiry + 1].operation.occurrence; break;
        }
        Stream refused(seal(bad), mf, capacity, policy);
        drive(image, refused, mutation >= 5 ? End::RefuseExpiry : End::RefuseReply);
        refuse([&] { (void)refused.encode(); });
    }
    std::cout << "fresh_process_replays=1 vm_host_outcomes=1 live_provider_lookups_or_calls=0"
                 " incompatible_or_truncated=2 before_mutation_refusals=7 m6=not-qualified\n";
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 4, "usage: checkpoint <capture|replay> compiled-image archive");
    const auto raw = read(argv[2], 8u << 20);
    const auto image = nvr::load(raw);
    const std::string_view action = argv[1];
    if (action == "capture") capture(image, identity(raw), argv[3]);
    else if (action == "replay") replay(image, identity(raw), identity(raw, 1), argv[3]);
    else throw std::invalid_argument("unsupported checkpoint fixture command");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
