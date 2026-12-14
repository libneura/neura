#include "nvm/machine.hpp"
#include "nvm/parallel_trace.hpp"
#include "nvm/trace.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>

namespace {
using namespace neura;
namespace pt = nvm::parallel_trace;
using Stream = pt::ObservableChannelStream;
using Step = nvm::ObservableEvent::Kind;
constexpr auto none = UINT64_MAX;
constexpr std::size_t capacity = 16;
const std::array<std::string, 2> args{"cancel", "second-waiter"};

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

pt::Manifest identity(std::span<const std::uint8_t> image, unsigned scenario) {
    util::Sha256 hash;
    hash.update("observable reference channel protocol 1; tier0 q1 no imports");
    hash.update(std::array{static_cast<std::uint8_t>(scenario)});
    hash.update(image);
    return hash.finish();
}

nvm::RunLimits limits(Stream* stream = nullptr) {
    nvm::RunLimits l;
    l.tier = 0;
    l.jit = jit::Mode::Off;
    l.task_quantum = 1;
    l.max_steps = 100'000;
    l.tier_check_off = "strict experimental observables";
    l.observable_stream = stream;
    return l;
}

// The actual suspended VM is inspected after a refusal. No test observer
// is configured that could synthesize cancellation or wake evidence.
bool still_waiting(const nvm::Execution& execution, unsigned count) {
    const auto snapshot = execution.debug_snapshot();
    const auto parked = std::ranges::count_if(snapshot.threads, [](const auto& thread) {
        return thread.state.starts_with("parked: receive on channel 1 (0 of 0 queued");
    });
    return parked == count && execution.dump_tasks(nvm::TaskDumpFormat::Text).find("cancellation: requested") == std::string::npos;
}

void run(const nvr::Image& image, unsigned scenario, Stream& stream, std::optional<unsigned> refused_waits = {},
         bool unsupported = false) {
    nvm::Execution execution(image, std::span(args).first(scenario), limits(&stream));
    const auto cannot_resume = [&] {
        for (bool whole : {false, true}) {
            bool blocked = false;
            try {
                if (whole) (void)execution.advance();
                else (void)execution.advance_slice(1);
            } catch (const std::invalid_argument&) { blocked = true; }
            check(blocked, "abandoned execution resumed");
        }
    };
    // Advance by a single logical step in rejected single-waiter cases
    // to record the actual parked receiver before the disputed operation.
    const bool exact_wait = refused_waits == 1 && !unsupported;
    using Receiver = std::pair<std::uint64_t, nvm::Execution::ObservableReceiverDebug>;
    std::optional<Receiver> before;
    try {
        for (unsigned turn = 0; turn < 100'000; ++turn) {
            if (const auto event = execution.advance_slice(exact_wait ? 1 : 32)) {
                check(event->kind == nvm::Event::Kind::Completed && event->status == 0,
                      "strict channel fixture failed or exposed an unvirtualized effect");
                check(!refused_waits && stream.state() == pt::State::complete, "expected real VM commitment refusal");
                return;
            }
            if (exact_wait) {
                for (const auto& task : execution.debug_snapshot().threads) {
                    if (auto wait = execution.observable_receiver_debug(task.id)) before = Receiver{task.id, *wait};
                }
            }
        }
    } catch (const pt::InvalidCapture&) {
        check(refused_waits && !unsupported && stream.state() == pt::State::incomplete &&
              still_waiting(execution, *refused_waits), "wrong record changed a live wait or cancellation bit");
        if (exact_wait) {
            check(before && before->second.queue_position == 0 && before->second.matching_entries == 1 &&
                  !before->second.stashed && !before->second.runnable &&
                  execution.observable_receiver_debug(before->first) == before->second,
                  "failed authorization changed the exact receiver FIFO, wait registration, result or stash");
        }
        cannot_resume();
        return;
    } catch (const std::invalid_argument&) {
        check(refused_waits && unsupported && stream.state() == pt::State::incomplete &&
              still_waiting(execution, *refused_waits), "unsupported scope changed a live wait or cancellation bit");
        cannot_resume();
        return;
    }
    throw std::runtime_error("observable channel fixture exceeded its progress bound");
}

template<class Call> void refuse_completion(Call run) {
    try { run(); } catch (const pt::InvalidCapture&) { return; }
    throw std::runtime_error("an incomplete or replay-only archive could be exported");
}

std::vector<std::uint8_t> encode(const pt::Capture& c) {
    pt::Journal out(c.manifest, capacity);
    for (const auto& event : c.events) {
        auto credit = out.reserve();
        check(credit && credit->commit([&]() noexcept { return event.operation; }), "could not seal negative archive");
    }
    check(out.finish(c.outcome), "could not close negative archive");
    return out.encode();
}

void expected(const pt::Capture& c, unsigned mode) {
    check(c.outcome == 0 && c.events.size() == (mode ? 2 : 5), "wrong authoritative commitment count");
    const auto op = [&](unsigned n, Step kind) -> const pt::Operation& {
        const auto& e = c.events.at(n).operation;
        check(e.kind == pt::Kind::observable_commit && e.phase == static_cast<unsigned>(kind), "wrong recorded transaction kind");
        return e;
    };
    const auto& first = op(0, Step::ReceiveWait);
    check(first.task == first.input && first.task != 0 && first.object == 1 && first.occurrence == 1,
          "first genuine waiter did not get a stable generation");
    if (mode) {
        const auto& cancelled = op(1, Step::ScopeCancel);
        check(cancelled.result == first.result && cancelled.input == first.task &&
              cancelled.object == first.object && cancelled.occurrence == first.occurrence,
              "cancellation did not target the exact active scope and wait generation");
    } else {
        const auto& sent = op(1, Step::HandoffSend);
        const auto& repeated = op(2, Step::ReceiveWait);
        const auto& second = op(3, Step::HandoffSend);
        const auto& after = op(4, Step::ScopeCancel);
        check(sent.object == first.object && sent.input == first.task && sent.occurrence == first.occurrence &&
              sent.result == 23 && repeated.task == first.task && repeated.object == first.object && repeated.occurrence == 2 &&
              second.input == repeated.task && second.occurrence == repeated.occurrence && second.result == 61 &&
              after.input == none && after.occurrence == 0 && after.result == first.result,
              "authoritative delivery, repeated wait generation, or later cancellation changed");
    }
}

void verify(const nvr::Image& image, std::span<const std::uint8_t> raw) {
    unsigned refused = 0, effects = 0, exhausted = 0;
    for (unsigned scenario : {0U, 1U}) {
        const auto mf = identity(raw, scenario);
        Stream capture(mf, capacity);
        run(image, scenario, capture);
        const auto bytes = capture.encode();
        const auto trace = pt::decode(bytes, mf, capacity);
        expected(trace, scenario);
        effects += trace.events.size();
        Stream replay(bytes, mf, capacity);
        run(image, scenario, replay);
        refuse_completion([&] { (void)replay.encode(); });

        // Reconstruction may pass checksum/shape validation yet still fail
        // against the true live waiter or earlier state at the commit point.
        for (unsigned mutation = 0; mutation < 3; ++mutation) {
            auto edited = trace;
            const unsigned index = scenario ? 1 : 3;
            auto& op = edited.events[index].operation;
            if (mutation == 0) op.occurrence = scenario ? 2 : 1; // stale generation on same channel/task
            else if (mutation == 1) op.result ^= 2; // wrong payload or scope, preserving shape
            else edited.events.erase(edited.events.begin() + index);
            Stream invalid(encode(edited), mf, capacity);
            run(image, scenario, invalid, 1);
            refuse_completion([&] { (void)invalid.encode(); });
            ++refused;
        }
        const std::array room{0U, 1U, 3U};
        for (auto bound : room) {
            if (scenario && bound > 1) continue;
            Stream exhausted_archive(mf, bound);
            run(image, scenario, exhausted_archive, bound ? 1 : 0);
            refuse_completion([&] { (void)exhausted_archive.encode(); });
            ++exhausted;
        }

        auto wrong = mf;
        wrong[0] ^= 1;
        refuse_completion([&] { Stream invalid(bytes, wrong, capacity); });
        auto legacy = nvm::record(image, {}, std::span(args).first(scenario), limits());
        check(nvm::replay(image, legacy, std::span(args).first(scenario), limits()).matches,
              "old trace path changed without optional stream");
        Stream stranded(mf, capacity);
        bool rejected = false;
        try { (void)nvm::record(image, {}, std::span(args).first(scenario), limits(&stranded)); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected, "observable stream entered v1-v4 recording");
        rejected = false;
        try { (void)nvm::replay(image, legacy, std::span(args).first(scenario), limits(&stranded)); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected, "observable stream entered v1-v4 replay");

        auto conflicting_modes = limits(&stranded);
        conflicting_modes.verify_concurrent_object_mark = true;
        rejected = false;
        try { nvm::Execution invalid(image, std::span(args).first(scenario), conflicting_modes); }
        catch (const std::invalid_argument& error) {
            rejected = std::string_view(error.what()) == "unsupported observable stream execution profile";
        }
        check(rejected && stranded.state() == pt::State::open,
              "object mark verifier or stream took ownership before rejecting the mixed mode");
        run(image, scenario, stranded);
        check(stranded.encode() == bytes, "mixed-mode refusal changed the subsequent canonical archive");
    }
    Stream multiple(identity(raw, 2), capacity);
    run(image, 2, multiple, 2, true);
    refuse_completion([&] { (void)multiple.encode(); });

    // Even a successfully published prefix cannot escape as a complete
    // archive while a guest continuation remains suspended.
    Stream interrupted(identity(raw, 0), capacity);
    {
        nvm::Execution partial(image, {}, limits(&interrupted));
        bool parked = false;
        for (unsigned step = 0; step < 10'000 && !parked; ++step) {
            check(!partial.advance_slice(1), "expected a live prefix before termination");
            parked = still_waiting(partial, 1);
        }
        check(parked, "interruption test never observed the actual committed wait");
    }
    check(interrupted.state() == pt::State::incomplete, "abandoned run retained open capture");
    refuse_completion([&] { (void)interrupted.encode(); });
    std::cout << "authoritative_observable_archives=2 committed_transactions=" << effects
              << " rejected_stale_or_wrong_transactions=" << refused << " capacity_exhaustion_cases=" << exhausted
              << " unsupported_multiwaits=1 incomplete_prefixes=1 m6=not-qualified\n";
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 2, "expected compiled observed channel fixture");
    std::ifstream stream(argv[1], std::ios::binary);
    check(stream.good(), "missing observed channel fixture");
    const std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(stream)), {});
    verify(nvr::load(image), image);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
