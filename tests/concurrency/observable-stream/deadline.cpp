#include "nvm/machine.hpp"
#include "nvm/parallel_trace.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>

namespace {
using namespace neura;
namespace pt = nvm::parallel_trace;
using Stream = pt::ObservableChannelStream;
using Kind = nvm::ObservableEvent::Kind;
constexpr auto policy = Stream::Policy::ScopedDeadline;
constexpr std::size_t capacity = 16;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

pt::Manifest identity(std::span<const std::uint8_t> raw, unsigned input) {
    util::Sha256 hash;
    hash.update("observable one live scope deadline v1; q1 tier0 no-provider");
    hash.update(std::array{static_cast<std::uint8_t>(input)});
    hash.update(raw);
    return hash.finish();
}

nvm::RunLimits limits(Stream& stream) {
    nvm::RunLimits l;
    l.tier = 0;
    l.jit = jit::Mode::Off;
    l.task_quantum = 1;
    l.max_steps = 100'000;
    l.tier_check_off = "private deadline stream";
    l.observable_stream = &stream;
    return l;
}

std::pair<std::size_t, std::size_t> parks(const nvm::Execution& run) {
    std::pair<std::size_t, std::size_t> counts{};
    for (const auto& task : run.debug_snapshot().threads) {
        counts.first += task.state.starts_with("parked: receive on channel 1 (0 of 0 queued");
        counts.second += task.state.starts_with("parked: receive on channel 2 (0 of 0 queued");
    }
    return counts;
}

enum class Refusal { None, WrongRecord, Unsupported };
void drive(const nvr::Image& image, Stream& stream, std::int64_t now, Refusal expected = Refusal::None,
           bool multiple = false) {
    const std::array<std::string, 1> args{"second target waiter"};
    nvm::Execution run(image, std::span(args).first(multiple ? 1 : 0), limits(stream));
    const std::pair<std::size_t, std::size_t> original_parks{multiple ? 2u : 1u, 1};
    bool waiting = false;
    for (unsigned turn = 0; turn < 10'000; ++turn) {
        if (auto event = run.advance_slice(32)) {
            if (event->kind == nvm::Event::Kind::Poll) continue;
            check(event->kind == nvm::Event::Kind::Waiting && event->timer && event->deadline == 100,
                  "the VM did not park behind the actual scope deadline");
            waiting = true;
            break;
        }
    }
    check(waiting && parks(run) == original_parks, "target and independent peer were not both parked");
    const auto before = run.observable_deadline_debug();
    check(before && before->scope == 2 && before->generation == 1 && before->deadline == 100 &&
          before->linked && !before->passed && !before->cancelled, "missing genuine scope deadline registration");
    check(run.advance_clock(99) == 0 && run.observable_deadline_debug() == before && parks(run) == original_parks,
          "a before-due virtual sample changed the timer or receivers");

    Refusal actual = Refusal::None;
    try {
        check(run.advance_clock(now) == 1, "one virtual expiry did not commit exactly one real deadline");
    } catch (const pt::InvalidCapture&) {
        actual = Refusal::WrongRecord;
    } catch (const std::invalid_argument&) {
        actual = Refusal::Unsupported;
    }
    check(actual == expected, "unexpected deadline eligibility outcome");
    if (expected != Refusal::None) {
        check(stream.failed() && run.observable_deadline_debug() == before && parks(run) == original_parks &&
              run.dump_tasks(nvm::TaskDumpFormat::Text).find("deadline passed") == std::string::npos,
              "refused eligibility consumed the deadline or touched either waiting queue");
        bool blocked = false;
        try { (void)run.advance_clock(now); }
        catch (const std::invalid_argument&) { blocked = true; }
        check(blocked && run.observable_deadline_debug() == before && parks(run) == original_parks,
              "abandoned stream advanced the physical timer after refusal");
        return;
    }
    check(!run.observable_deadline_debug() && parks(run) == std::pair<std::size_t, std::size_t>{0, 1},
          "valid scope expiry did not wake just the affected receiver");
    for (unsigned turn = 0; turn < 10'000; ++turn) {
        if (auto event = run.advance_slice(32)) {
            check(event->kind == nvm::Event::Kind::Completed && event->status == 0 &&
                  stream.state() == pt::State::complete, "expiry changed peer payload, target result or final status");
            return;
        }
    }
    throw std::runtime_error("deadline fixture did not terminate");
}

std::vector<std::uint8_t> encode(const pt::Capture& trace) {
    pt::Journal out(trace.manifest, capacity);
    for (const auto& e : trace.events) {
        auto ticket = out.reserve();
        check(ticket && ticket->commit([&]() noexcept { return e.operation; }), "cannot write malformed outcome test");
    }
    check(out.finish(trace.outcome), "cannot seal malformed outcome test");
    return out.encode();
}

void no_export(const Stream& stream) {
    try { (void)stream.encode(); }
    catch (const pt::InvalidCapture&) { return; }
    throw std::runtime_error("partial compound expiration escaped as complete");
}

void verify(const nvr::Image& image, std::span<const std::uint8_t> raw) {
    const auto manifest = identity(raw, 0);
    unsigned refusals = 0, traces = 0, records = 0;
    for (std::int64_t due_sample : {100, 103}) {
        Stream original(manifest, capacity, policy);
        drive(image, original, due_sample);
        const auto archive = original.encode();
        Stream repeat(manifest, capacity, policy);
        drive(image, repeat, due_sample);
        check(repeat.encode() == archive, "repeated committed order changed");
        Stream replay(archive, manifest, capacity, policy);
        drive(image, replay, due_sample);

        const auto trace = pt::decode(archive, manifest, capacity);
        const auto index = [&](Kind type) {
            const auto found = std::ranges::find_if(trace.events, [&](const auto& event) {
                return event.operation.kind == pt::Kind::observable_commit &&
                       event.operation.phase == static_cast<unsigned>(type);
            });
            check(found != trace.events.end(), "missing observable deadline step");
            return static_cast<std::size_t>(found - trace.events.begin());
        };
        const auto timer = index(Kind::ScopeDeadlineExpire);
        const auto& arm = trace.events[index(Kind::ScopeDeadlineArm)].operation;
        const auto& expiry = trace.events[timer].operation;
        const auto& cancel = trace.events[index(Kind::ScopeCancel)].operation;
        const auto& peer_result = trace.events[index(Kind::HandoffSend)].operation;
        check(trace.outcome == 0 && trace.events.size() == 6 && timer == 3 &&
              index(Kind::ScopeCancel) == timer + 1 && arm.object == 2 && arm.result == 100 &&
              expiry.input == arm.result && expiry.object == arm.object && expiry.occurrence == arm.occurrence &&
              expiry.result == static_cast<std::uint64_t>(due_sample) &&
              cancel.object == 1 && cancel.result == arm.object && peer_result.object == 2 && peer_result.result == 17,
              "compound expiry/cancel and independent peer do not match actual order");
        ++traces;
        records += trace.events.size();

        for (unsigned alteration = 0; alteration < 5; ++alteration) {
            auto changed = trace;
            if (alteration == 0) ++changed.events[timer].operation.occurrence;
            else if (alteration == 1) ++changed.events[timer].operation.result;
            else if (alteration == 2) ++changed.events[timer + 1].operation.occurrence;
            else if (alteration == 3) changed.events.erase(changed.events.begin() + timer + 1);
            else std::swap(changed.events[timer], changed.events[timer + 1]);
            Stream invalid(encode(changed), manifest, capacity, policy);
            drive(image, invalid, due_sample, Refusal::WrongRecord);
            no_export(invalid);
            ++refusals;
        }
    }
    for (const auto budget : {3U, 4U}) { // No credit, then one credit for a required two-record transaction.
        Stream small(manifest, budget, policy);
        drive(image, small, 100, Refusal::WrongRecord);
        no_export(small);
    }
    Stream multiple(identity(raw, 1), capacity, policy);
    drive(image, multiple, 100, Refusal::Unsupported, true);
    no_export(multiple);
    {
        Stream old(manifest, capacity);
        bool rejected = false;
        try { nvm::Execution unsupported(image, {}, limits(old)); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected, "channel-only policy admitted a scope deadline");
        no_export(old);
    }
    std::cout << "scope_deadline_archives=" << traces << " authoritative_records=" << records
              << " repeat_byte_identity=2 workerless_reexecutions=2 wrong_commits_prevented=" << refusals
              << " compound_capacity_refusals=2 unsupported_multiwait=1 independent_parked_peer=verified"
                 " provider_io=0 m6=not-qualified\n";
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 2, "expected compiled scope deadline fixture");
    std::ifstream file(argv[1], std::ios::binary);
    check(file.good(), "missing scope deadline fixture");
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
    verify(nvr::load(bytes), bytes);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
