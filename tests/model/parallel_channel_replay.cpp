// Standalone (run from repository root):
// c++ -std=c++20 -pthread -Isrc tests/model/parallel_channel_replay.cpp src/nvm/parallel_trace.cpp src/nvm/parallel_workers.cpp -o /tmp/parallel-channel-replay
// /tmp/parallel-channel-replay
#include "nvm/parallel_channel.hpp"
#include "nvm/parallel_trace.hpp"
#include "nvm/parallel_workers.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <set>
#include <thread>

namespace trace = neura::nvm::parallel_trace;
using neura::nvm::ParallelWorkers;
using neura::nvm::experimental::ParallelChannel;
using Status = ParallelChannel::Status;

constexpr unsigned tasks = 3;
constexpr unsigned steps = 6;
constexpr std::uint64_t logical_first = 100;
constexpr unsigned channel_capacity = 2;

void check(bool pass, const char* what) {
    if (!pass) {
        std::cerr << what << '\n';
        std::abort();
    }
}

enum class Action : std::uint8_t { send, receive, close, submit, answer };
constexpr std::array<std::array<Action, steps>, tasks> actions{{
    {Action::send, Action::receive, Action::send, Action::send, Action::receive, Action::receive},
    {Action::receive, Action::send, Action::receive, Action::send, Action::receive, Action::send},
    {Action::receive, Action::submit, Action::send, Action::answer, Action::close, Action::send},
}};

trace::Operation operation(std::uint64_t id, unsigned step) {
    const auto action = actions[id - logical_first][step];
    const auto kind = action == Action::submit ? trace::Kind::intent :
        action == Action::answer ? trace::Kind::answer : trace::Kind::shared;
    const auto input = action == Action::send ? id * 100 + step :
        action == Action::submit || action == Action::answer ? 901 : 0;
    return {id, static_cast<std::uint64_t>(action), step, kind == trace::Kind::shared ? 81u : 82u, input, 0, kind, 0};
}

std::uint64_t pack(Status status, std::uint64_t value = 0) {
    return (value << 8) | static_cast<std::uint64_t>(status);
}

std::uint64_t perform(ParallelChannel& channel, const trace::Operation& op) {
    switch (static_cast<Action>(op.site)) {
    case Action::send: return pack(channel.send(op.input, false).status);
    case Action::receive: {
        const auto result = channel.receive(false);
        return pack(result.status, result.value);
    }
    case Action::close: return channel.close();
    default: std::abort();
    }
}

struct VirtualState {
    bool pending = false;
    std::uint64_t response = 0;
};

bool valid_response(std::uint64_t value, const void* context) noexcept {
    return static_cast<const VirtualState*>(context)->pending && value <= 7;
}

struct Recording {
    std::vector<std::uint8_t> bytes;
    unsigned executed;
};

Recording record(const trace::Manifest& manifest, unsigned seed, unsigned capacity) {
    ParallelWorkers workers(tasks, tasks);
    ParallelChannel channel(1, channel_capacity, 0);
    trace::Journal journal(manifest, capacity);
    std::mutex transition;
    VirtualState provider;
    unsigned executed = 0;
    std::atomic<unsigned> ready = 0;
    std::atomic<bool> started = false;
    std::array<std::thread, tasks> threads;
    for (unsigned i = 0; i < tasks; ++i) check(workers.submit(logical_first + i).has_value(), "admit tasks");
    for (unsigned worker = 0; worker < tasks; ++worker) {
        threads[worker] = std::thread([&, worker] {
            auto task = workers.take(worker);
            check(task.has_value(), "take independent task");
            ++ready;
            while (ready < tasks) std::this_thread::yield();
            // Change the first eligible task deterministically, then let the
            // real workers contend and occasionally yield outside locks.
            if (task->payload != logical_first + seed % tasks) {
                while (!started.load(std::memory_order_acquire)) std::this_thread::yield();
            }
            for (unsigned step = 0; step < steps; ++step) {
                if ((seed + step + worker) % 3 == 0) std::this_thread::yield();
                auto ticket = journal.reserve(); // reserve before transition locks
                {
                    const std::lock_guard lock(transition);
                    if (!ticket) {
                        journal.mark_incomplete();
                        break;
                    }
                    if (journal.state() != trace::State::open) break;
                    auto op = operation(task->payload, step);
                    if (op.kind == trace::Kind::intent) {
                        provider.pending = true;
                    } else if (op.kind == trace::Kind::answer) {
                        check(provider.pending, "virtual request exists");
                        provider.pending = false;
                        op.result = seed % 8;
                    } else {
                        op.result = perform(channel, op);
                    }
                    // The harness owns all access, including retirement. The
                    // enclosing transition lock prevents any channel operation,
                    // observer, or abort from interleaving before publication.
                    check(ticket->commit([&]() noexcept { return op; }), "record committed channel effect");
                    ++executed;
                    started.store(true, std::memory_order_release);
                }
            }
            check(workers.complete(worker, *task), "release task");
        });
    }
    for (auto& thread : threads) thread.join();
    workers.stop();
    if (journal.state() == trace::State::incomplete) {
        try {
            (void)journal.encode();
            check(false, "must not export partial run");
        } catch (const trace::InvalidCapture&) {}
        return {{}, executed};
    }
    check(journal.finish(executed), "complete trace");
    return {journal.encode(), executed};
}

void replay(const trace::Manifest& manifest, const Recording& capture, const std::array<unsigned, tasks>& order,
            unsigned seed, bool tampered = false) {
    trace::Gate gate(capture.bytes, manifest, tasks * steps);
    ParallelChannel channel(2, channel_capacity, 0);
    std::deque<std::uint64_t> fifo;
    VirtualState provider;
    bool closed = false;
    std::array<unsigned, tasks> pc{};
    for (unsigned count = 0; count < capture.executed; ++count) {
        bool advanced = false;
        for (const auto slot : order) {
            if (pc[slot] == steps) continue;
            auto op = operation(slot + logical_first, pc[slot]);
            const auto action = static_cast<Action>(op.site);
            // Independent expectation computation. No channel mutation or
            // provider submission until the gate accepts this transition.
            switch (action) {
            case Action::send:
                op.result = pack(closed ? Status::Closed :
                    fifo.size() == channel_capacity ? Status::WouldBlock : Status::Sent);
                break;
            case Action::receive:
                op.result = fifo.empty() ? pack(closed ? Status::Closed : Status::WouldBlock) :
                    pack(Status::Value, fifo.front());
                break;
            case Action::close: op.result = !closed; break;
            default: break;
            }
            const auto decision = action == Action::answer ?
                gate.observe(op, valid_response, &provider) : gate.commit(op);
            if (decision.status == trace::GateStatus::parked) continue;
            if (tampered && decision.status == trace::GateStatus::result_mismatch) return;
            check(decision.status == trace::GateStatus::committed, "replay legal transition");
            if (action == Action::submit) {
                provider.pending = true;
            } else if (action == Action::answer) {
                check(decision.observation == seed % 8, "virtual response matches recording");
                provider.pending = false;
            } else {
                check(perform(channel, op) == op.result, "independent FIFO agrees with actual channel");
                if (action == Action::send && op.result == pack(Status::Sent)) fifo.push_back(op.input);
                if (action == Action::receive && !fifo.empty()) fifo.pop_front();
                if (action == Action::close) closed = true;
            }
            ++pc[slot];
            advanced = true;
            break;
        }
        check(advanced, "single caller progresses by skipping parked tasks");
    }
    check(!tampered && !provider.pending && gate.finish(capture.executed).status == trace::GateStatus::complete,
          "replay matches terminal state");
}

int main() {
    trace::Manifest manifest{};
    manifest.front() = 1;
    unsigned captures = 0, replays = 0, transitions = 0;
    std::set<std::array<std::uint64_t, tasks * steps>> schedules;
    for (unsigned seed = 0; seed < 36; ++seed) {
        const auto recorded = record(manifest, seed, tasks * steps);
        check(!recorded.bytes.empty() && recorded.executed == tasks * steps, "lossless concurrent capture");
        ++captures;
        transitions += recorded.executed;
        const auto capture = trace::decode(recorded.bytes, manifest, tasks * steps);
        std::array<std::uint64_t, tasks * steps> topology{};
        for (const auto& [sequence, op] : capture.events) topology[sequence] = op.task;
        schedules.insert(topology);
        std::array<unsigned, tasks> order{0, 1, 2};
        do {
            replay(manifest, recorded, order, seed);
            ++replays;
        } while (std::next_permutation(order.begin(), order.end()));
        auto partial = record(manifest, seed, 3);
        check(partial.bytes.empty() && partial.executed <= 3, "saturation never mutates without reservation");

        if (seed == 0) {
            // Structurally valid recording with an impossible result at its
            // first channel transition. Build through the normal writer.
            trace::Journal invalid(manifest, recorded.executed);
            bool corrupted = false;
            for (const auto& event : capture.events) {
                auto op = event.operation;
                if (!corrupted && op.kind == trace::Kind::shared) {
                    op.result ^= 0x100'0000;
                    corrupted = true;
                }
                auto ticket = invalid.reserve();
                check(ticket && ticket->commit([&]() noexcept { return op; }), "archive mismatched result");
            }
            check(corrupted && invalid.finish(recorded.executed), "finish invalid semantic recording");
            replay(manifest, {invalid.encode(), recorded.executed}, order, seed, true);
        }
    }
    check(schedules.size() >= tasks, "capture multiple actual schedules");
    std::cout << captures << " prototype captures across " << schedules.size() << " schedules; "
              << transitions << " recorded transitions; " << replays << " one-caller replays\n";
}
