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
constexpr auto policy = Stream::Policy::ScopedCancelBatch;
constexpr std::size_t capacity = 24;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

pt::Manifest identity(std::span<const std::uint8_t> raw, unsigned input) {
    util::Sha256 hash;
    hash.update("observable explicit scope cancellation batches v1; q1 tier0 no-provider");
    hash.update(std::array{static_cast<std::uint8_t>(input)});
    hash.update(raw);
    return hash.finish();
}

nvm::RunLimits limits(Stream* stream = nullptr) {
    nvm::RunLimits l;
    l.tier = 0;
    l.jit = jit::Mode::Off;
    l.task_quantum = 1;
    l.max_steps = 100'000;
    l.tier_check_off = "private scope cancellation batch";
    l.observable_stream = stream;
    return l;
}

using Parks = std::vector<std::pair<std::uint64_t, std::string>>;
Parks parks(const nvm::Execution& run) {
    Parks out;
    for (const auto& t : run.debug_snapshot().threads)
        if (t.state.starts_with("parked: receive on channel ")) out.emplace_back(t.id, t.state);
    std::ranges::sort(out);
    return out;
}

enum class Refusal { None, Invalid, Unsupported };
void drive(const nvr::Image& image, unsigned count, Stream& stream, Refusal expected = Refusal::None) {
    const std::vector<std::string> args(count - 2, "additional waiter");
    nvm::Execution run(image, args, limits(&stream));
    Parks before;
    for (unsigned turn = 0; turn < 10'000; ++turn) {
        check(!run.advance_slice(1), "guest emitted an effect before target and peer parked");
        auto current = parks(run);
        if (current.size() == count + 1) {
            before = std::move(current);
            break;
        }
    }
    check(before.size() == count + 1, "not all exact target and peer receivers parked");
    check(before.front().second.starts_with("parked: receive on channel 3 ") &&
          before[1].second.starts_with("parked: receive on channel 1 ") &&
          before[2].second.starts_with("parked: receive on channel 2 "), "fixture did not exercise three real channels");

    std::vector<nvm::Execution::ObservableReceiverDebug> registrations;
    for (const auto& [id, state] : before) {
        (void)state;
        const auto active = run.observable_receiver_debug(id);
        check(active && active->queue_generation != 0 && active->queue_generation == active->registered_generation &&
              active->queue_position < active->queue_size && active->matching_entries == 1 && !active->cancelled,
              "fixture did not establish exact VM receiver queue and registration membership");
        registrations.push_back(*active);
    }

    Refusal actual = Refusal::None;
    try {
        for (unsigned turn = 0; turn < 10'000; ++turn) {
            if (const auto event = run.advance_slice(32)) {
                check(expected == Refusal::None && event->kind == nvm::Event::Kind::Completed &&
                      event->status == 0 && stream.state() == pt::State::complete,
                      "wrong VM result or an unvirtualized effect");
                return;
            }
        }
    } catch (const pt::InvalidCapture&) {
        actual = Refusal::Invalid;
    } catch (const std::invalid_argument&) {
        actual = Refusal::Unsupported;
    }
    check(expected != Refusal::None && actual == expected && stream.failed(),
          "expected a terminal pre-commit refusal");
    check(parks(run) == before &&
          run.dump_tasks(nvm::TaskDumpFormat::Text).find("cancellation: requested") == std::string::npos,
          "pre-commit refusal changed affected or independent queue, or set a cancellation mark");
    for (std::size_t i = 0; i < before.size(); ++i)
        check(run.observable_receiver_debug(before[i].first) == registrations[i],
              "refusal changed original queue membership, order, generation or scope cancellation");
    try { (void)run.advance(); } catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("abandoned run resumed");
}

template<class Call> void must_refuse(Call f) {
    try { f(); } catch (const pt::InvalidCapture&) { return; }
    throw std::runtime_error("incomplete archive can be exported");
}

std::vector<std::uint8_t> seal(const pt::Capture& c) {
    pt::Journal out(c.manifest, capacity);
    for (const auto& e : c.events) {
        auto t = out.reserve();
        check(t && t->commit([&]() noexcept { return e.operation; }), "cannot seal shaped fixture archive");
    }
    check(out.finish(c.outcome), "cannot complete shaped fixture archive");
    return out.encode();
}

bool is(const pt::Operation& op, Step kind) {
    return op.kind == pt::Kind::observable_commit && op.phase == static_cast<unsigned>(kind);
}

void run(const nvr::Image& image, std::span<const std::uint8_t> raw) {
    unsigned exhausted = 0, modified = 0, waits = 0;
    for (unsigned count : {2u, 3u, 8u}) {
        const auto mf = identity(raw, count);
        Stream capture(mf, capacity, policy);
        drive(image, count, capture);
        const auto bytes = capture.encode();
        Stream again(mf, capacity, policy);
        drive(image, count, again);
        check(again.encode() == bytes, "canonical task-ordered receipt was not repeatable");
        Stream replay(bytes, mf, capacity, policy);
        drive(image, count, replay);
        const auto trace = pt::decode(bytes, mf, capacity);
        const auto prefix = count + 1;
        const auto& marker = trace.events.at(prefix).operation;
        check(trace.events.size() == 2 * count + 3 && is(marker, Step::ScopeCancelBatch) &&
              marker.object == count && marker.input == UINT64_MAX, "batch cardinality not published exactly");
        const auto& peer = trace.events.front().operation;
        std::uint64_t last = 0;
        for (unsigned i = 1; i <= count; ++i) {
            const auto& member = trace.events.at(prefix + i).operation;
            const auto& original = trace.events.at(i).operation;
            check(is(member, Step::ScopeCancel) && is(original, Step::ReceiveWait) && member.task == marker.task &&
                  member.site == marker.site && member.result == marker.result && member.result == original.result &&
                  member.input > last && member.input == original.task && member.object == original.object &&
                  member.occurrence == original.occurrence && member.input != peer.task,
                  "member did not identify the actual still-registered logical receiver in canonical order");
            last = member.input;
        }
        const auto& after = trace.events.back().operation;
        check(is(peer, Step::ReceiveWait) && is(after, Step::HandoffSend) && after.object == peer.object &&
              after.input == peer.task && after.occurrence == peer.occurrence && after.result == 17,
              "the independent peer did not survive cancellation under its original registration");
        waits += count;

        const auto final_member = prefix + count;
        for (unsigned mutation = 0; mutation < 7; ++mutation) {
            auto bad = trace;
            auto& tail = bad.events[final_member].operation;
            switch (mutation) {
            case 0: ++tail.occurrence; break;
            case 1: tail.result += 10; break;
            case 2: ++tail.input; break;
            case 3: std::swap(bad.events[final_member], bad.events[final_member - 1]); break;
            case 4: bad.events.erase(bad.events.begin() + final_member); break;
            case 5: {
                auto extra = bad.events[final_member];
                ++extra.operation.input;
                ++extra.operation.occurrence;
                bad.events.insert(bad.events.begin() + final_member + 1, extra);
                break;
            }
            case 6: bad.events[prefix].operation.object = count == 8 ? 7 : count + 1; break;
            }
            Stream refused(seal(bad), mf, capacity, policy);
            drive(image, count, refused, Refusal::Invalid);
            must_refuse([&] { (void)refused.encode(); });
            ++modified;
        }
        for (unsigned available = 0; available <= count; ++available) {
            Stream refused(mf, prefix + available, policy);
            drive(image, count, refused, Refusal::Invalid);
            must_refuse([&] { (void)refused.encode(); });
            ++exhausted;
        }
        for (const auto old : {Stream::Policy::ChannelsOnly, Stream::Policy::ScopedDeadline}) {
            Stream previous(mf, capacity, old);
            drive(image, count, previous, Refusal::Unsupported);
            must_refuse([&] { (void)previous.encode(); });
        }
        const std::vector<std::string> args(count - 2, "additional waiter");
        const auto legacy = nvm::record(image, {}, args, limits());
        check(nvm::replay(image, legacy, args, limits()).matches, "unchanged v1–4 path regressed");
    }
    Stream too_large(identity(raw, 9), capacity, policy);
    drive(image, 9, too_large, Refusal::Unsupported);
    must_refuse([&] { (void)too_large.encode(); });
    std::cout << "atomic_scope_batches=3 repeated_captures=3 workerless_replays=3 affected_waits=" << waits
              << " malformed_or_wrong_suffixes=" << modified << " short_capacity_cases=" << exhausted
              << " old_policy_refusals=6 over_bound_refusals=1 peer_survived=verified m6=not-qualified\n";
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 2, "expected compiled cancellation batch fixture");
    std::ifstream source(argv[1], std::ios::binary);
    check(source.good(), "missing compiled cancellation batch fixture");
    const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(source)), {});
    run(nvr::load(raw), raw);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
