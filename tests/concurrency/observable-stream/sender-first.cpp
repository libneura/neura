#include "nvm/machine.hpp"
#include "nvm/parallel_trace.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <fstream>
#include <iostream>

namespace {
using namespace neura;
namespace pt = nvm::parallel_trace;
using Stream = pt::ObservableChannelStream;
using Step = nvm::ObservableEvent::Kind;
using Debug = nvm::Execution::ObservableSenderFirstDebug;
constexpr auto sender_first = Stream::Policy::SenderFirstV1;
constexpr std::size_t capacity = 16;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
std::vector<std::uint8_t> read(const char* path) {
    std::ifstream f(path, std::ios::binary);
    check(f.good(), "missing sender-first fixture or archive");
    return {std::istreambuf_iterator<char>(f), {}};
}
pt::Manifest identify(std::span<const std::uint8_t> bytes, bool old = false) {
    util::Sha256 h;
    h.update(old ? "neura-observable-channels-only-legacy; q1 Tier0 100000 steps, no host"
                 : "neura-observable-sender-first-v1; q1 Tier0 100000 steps, no host");
    h.update(bytes);
    return h.finish();
}
struct Accounting {
    std::uint64_t steps, ticks;
    std::vector<std::uint64_t> schedule;
    bool operator==(const Accounting&) const = default;
};
nvm::RunLimits limits(Stream* stream, std::vector<std::uint64_t>& schedule) {
    nvm::RunLimits l;
    l.tier = 0;
    l.jit = jit::Mode::Off;
    l.task_quantum = 1;
    l.max_steps = 100'000;
    l.observable_stream = stream;
    l.schedule = &schedule;
    return l;
}

Accounting run(const nvr::Image& image, Stream* stream, const pt::Operation* refused = nullptr,
               const pt::Operation* last_wait = nullptr) {
    Accounting account{};
    nvm::Execution execution(image, {}, limits(stream, account.schedule));
    std::optional<Debug> parked;
    try {
        for (unsigned k = 0; k < 100'000; ++k) {
            if (const auto event = execution.advance_slice(1)) {
                check(!refused && event->kind == nvm::Event::Kind::Completed && event->status == 0,
                      "wrong sender-first terminal result");
                check(!stream || stream->state() == pt::State::complete, "sender-first journal did not seal");
                account.steps = execution.steps();
                account.ticks = execution.tick();
                return account;
            }
            if (last_wait) {
                const auto debug = execution.observable_sender_first_debug(last_wait->input, last_wait->object);
                if (debug && debug->registered_generation == last_wait->occurrence && !parked) parked = debug;
            }
        }
    } catch (const pt::InvalidCapture&) {
        check(refused && stream && stream->state() == pt::State::incomplete, "unexpected sender-first refusal");
        const auto task = execution.observable_sender_first_debug(refused->input, refused->object);
        const auto phase = static_cast<Step>(refused->phase);
        check(task.has_value(), "live refused sender is missing");
        if (phase == Step::SendWait) {
            check(!task->sending && !task->registered_generation && !task->queue_generation &&
                  !task->queue_size && !task->offer, "rejected wait published registration or offer");
        } else {
            check(last_wait && parked && *task == *parked && task->sending && !task->runnable &&
                  task->queue_position == 0 && task->queue_size == 1 &&
                  task->registered_generation == last_wait->occurrence &&
                  task->queue_generation == last_wait->occurrence && task->offer == last_wait->result,
                  "rejected handoff changed the genuine FIFO, offer, waiter revision or result slot");
            const auto receiver = execution.observable_sender_first_debug(refused->task, refused->object);
            check(receiver && !receiver->stashed, "rejected handoff published the receiver stash");
        }
        for (bool whole : {false, true}) {
            bool stopped = false;
            try {
                if (whole) (void)execution.advance();
                else (void)execution.advance_slice(1);
            } catch (const std::invalid_argument&) { stopped = true; }
            check(stopped, "rejected sender-first execution resumed");
        }
        bool unsealed = false;
        try { (void)stream->encode(); } catch (const pt::InvalidCapture&) { unsealed = true; }
        check(unsealed, "refused sender-first execution exported an archive");
        return account;
    }
    throw std::runtime_error("sender-first fixture exceeded its progress bound");
}

std::vector<std::uint8_t> encode(const pt::Capture& c) {
    pt::Journal j(c.manifest, capacity);
    for (const auto& event : c.events) {
        auto credit = j.reserve();
        check(credit && credit->commit([&]() noexcept { return event.operation; }), "bad negative archive setup");
    }
    check(j.finish(c.outcome), "could not seal negative archive");
    return j.encode();
}

void verify(const nvr::Image& image, pt::Manifest manifest, pt::Manifest old,
            std::span<const std::uint8_t> bytes) {
    const auto capture = pt::decode(bytes, manifest, capacity);
    check(capture.outcome == 0 && capture.events.size() == 4, "expected two genuine sender-first exchanges");
    for (std::size_t i : {0, 2}) {
        const auto& park = capture.events[i].operation;
        const auto& handoff = capture.events[i + 1].operation;
        const std::uint64_t value = i ? 63 : 23;
        check(park.kind == pt::Kind::observable_commit && park.phase == static_cast<unsigned>(Step::SendWait) &&
              handoff.kind == pt::Kind::observable_commit && handoff.phase == static_cast<unsigned>(Step::HandoffReceive) &&
              park.task && park.task == park.input && handoff.input == park.task && handoff.task == 0 &&
              park.object == 1 && handoff.object == park.object && park.site < handoff.site &&
              park.occurrence == 1 + i/2 && handoff.occurrence == park.occurrence &&
              park.result == value && handoff.result == value, "wrong live park or receive chronology");
    }
    const auto& earlier = capture.events[0].operation;
    const auto& later = capture.events[2].operation;
    const auto& effect = capture.events[3].operation;
    check(earlier.task == later.task && capture.events[1].operation.site < later.site, "no distinct wait lifetimes");
    Stream virtual_tape(bytes, manifest, capacity, sender_first);
    const auto actual = run(image, &virtual_tape);
    check(actual == run(image, nullptr), "Reference path changed steps, ticks or actual selected task order");
    for (std::size_t cap : {2, 3}) {
        Stream short_capture(manifest, cap, sender_first);
        (void)run(image, &short_capture, &capture.events[cap].operation, cap == 3 ? &later : nullptr);
    }
    for (int corruption = 0; corruption < 3; ++corruption) {
        auto bad = capture;
        auto& row = bad.events[3].operation;
        if (corruption == 0) row.result ^= 1;
        if (corruption == 1) ++row.occurrence;
        if (corruption == 2) bad.events.pop_back();
        const auto wrong = encode(bad);
        Stream diverged(wrong, manifest, capacity, sender_first);
        (void)run(image, &diverged, &effect, &later);
    }
    auto wrong_terminal = capture;
    wrong_terminal.outcome = 1;
    auto trailing_row = capture;
    trailing_row.events.push_back({capture.events.back().sequence + 1, effect});
    for (const auto* c : {&wrong_terminal, &trailing_row}) {
        const auto wrong = encode(*c);
        Stream terminal(wrong, manifest, capacity, sender_first);
        bool failed = false;
        try { (void)run(image, &terminal); } catch (const std::runtime_error&) {
            failed = terminal.state() == pt::State::incomplete;
        }
        check(failed, "wrong terminal or unconsumed row was accepted");
    }
    bool wrong_manifest = false, truncated = false;
    try { Stream old_reader(bytes, old, capacity); }
    catch (const pt::InvalidCapture&) { wrong_manifest = true; }
    try { Stream broken(bytes.first(bytes.size() - 1), manifest, capacity, sender_first); }
    catch (const pt::InvalidCapture&) { truncated = true; }
    check(wrong_manifest && truncated, "old manifest or physically short archive was accepted");
    std::cout << "sender_first=2 native_workers=0 ticks=" << actual.ticks << " steps=" << actual.steps
              << " exact_rejection_controls=9\n";
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 4, "expected image, --record or --replay, and archive path");
    const auto raw = read(argv[1]);
    const auto image = nvr::load(raw);
    const auto manifest = identify(raw);
    if (std::string_view(argv[2]) == "--record") {
        Stream tape(manifest, capacity, sender_first);
        const auto actual = run(image, &tape);
        check(actual == run(image, nullptr), "recording changed Reference steps, ticks or selections");
        const auto bytes = tape.encode();
        std::ofstream output(argv[3], std::ios::binary);
        output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        output.close();
        check(output.good(), "sender-first archive did not close");
    } else {
        check(std::string_view(argv[2]) == "--replay", "unknown stream operation");
        verify(image, manifest, identify(raw, true), read(argv[3]));
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
