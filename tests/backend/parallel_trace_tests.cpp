// Standalone:
// c++ -std=c++20 -pthread -Isrc tests/backend/parallel_trace_tests.cpp src/nvm/parallel_trace.cpp -o /tmp/parallel-trace
// /tmp/parallel-trace
#include "nvm/parallel_trace.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string_view>
#include <thread>

namespace trace = neura::nvm::parallel_trace;
using Bytes = std::vector<std::uint8_t>;

void check(bool pass, std::string_view what) {
    if (!pass) {
        std::cerr << what << '\n';
        std::abort();
    }
}

template<typename Fn>
void invalid(Fn fn) {
    try {
        fn();
    } catch (const trace::InvalidCapture&) {
        return;
    }
    check(false, "accepted invalid capture");
}

trace::Operation intent() noexcept {
    return {0x111, 0x222, 0x333, 0x444, 0x555, 0x666, trace::Kind::intent, 3};
}

constexpr std::uint64_t task_a = 41, task_b = 52, task_provider = 63;

trace::Operation next_operation(std::uint64_t task, unsigned step, std::uint64_t counter) {
    if (task != task_provider) return {task, 32, step, 123, 1, counter, trace::Kind::shared, 0};
    if (step == 0) return {task, 17, step, 27, 88, 0, trace::Kind::intent, 0};
    return {task, 17, step, 27, 88, 1, trace::Kind::answer, 1};
}

bool answer_legal(std::uint64_t value, const void* pending) noexcept {
    return *static_cast<const bool*>(pending) && value <= 1;
}

void check_gate(const trace::Manifest& manifest) {
    const std::array<std::array<std::uint64_t, 6>, 3> schedules{{
        {task_a, task_provider, task_a, task_b, task_provider, task_b},
        {task_b, task_b, task_provider, task_provider, task_a, task_a},
        {task_provider, task_a, task_b, task_a, task_b, task_provider},
    }};
    for (const auto& order : schedules) {
        trace::Journal record(manifest, order.size());
        std::array<unsigned, 3> steps{};
        auto slot = [](std::uint64_t task) { return (task - task_a) / 11; };
        std::uint64_t counter = 0;
        for (const auto task : order) {
            const auto operation = next_operation(task, steps[slot(task)]++, counter);
            counter += operation.kind == trace::Kind::shared;
            auto ticket = record.reserve();
            check(ticket && ticket->commit([&]() noexcept { return operation; }), "record schedule");
        }
        check(record.finish(counter), "record terminal outcome");
        const auto bytes = record.encode();
        std::array<std::uint64_t, 3> queue{task_a, task_b, task_provider};
        do {
            trace::Gate replay(bytes, manifest, order.size());
            steps.fill(0);
            counter = 0;
            bool pending = false;
            unsigned observations = 0;
            for (const auto expected_task : order) {
                bool progressed = false;
                for (const auto task : queue) {
                    if (steps[slot(task)] == 2) continue;
                    auto op = next_operation(task, steps[slot(task)], counter);
                    auto decision = op.kind == trace::Kind::answer
                        ? replay.observe(op, answer_legal, &pending) : replay.commit(op);
                    if (decision.status == trace::GateStatus::parked) {
                        check(!decision.observation && decision.expected->task == expected_task,
                              "parked task cannot consume, observe or occupy worker");
                        continue;
                    }
                    check(decision.status == trace::GateStatus::committed && task == expected_task,
                          "eligible operation executes on same caller");
                    if (op.kind == trace::Kind::intent) pending = true; // local, no external call.
                    if (op.kind == trace::Kind::answer) {
                        check(decision.observation == 1, "recorded virtual answer");
                        pending = false;
                        ++observations;
                    }
                    if (op.kind == trace::Kind::shared) ++counter;
                    ++steps[slot(task)];
                    progressed = true;
                    break;
                }
                check(progressed, "eligible task always makes progress");
            }
            check(counter == 4 && observations == 1 && !pending, "replayed program outcomes");
            check(replay.finish(counter).status == trace::GateStatus::complete, "replay finishes exactly");
        } while (std::next_permutation(queue.begin(), queue.end()));

        auto start = next_operation(order.front(), 0, 0);
        for (unsigned mutation = 0; mutation < 5; ++mutation) {
            trace::Gate revoked(bytes, manifest, order.size());
            auto op = start;
            switch (mutation) {
            case 0: ++op.site; break;
            case 1: ++op.occurrence; break;
            case 2: ++op.phase; break;
            case 3: ++op.object; break;
            case 4: op.kind = trace::Kind::limit; break;
            }
            const auto failed = revoked.commit(op);
            check(failed.status == trace::GateStatus::identity_mismatch && failed.sequence == 0 &&
                  failed.expected != failed.attempted, "diagnose wrong operation identity");
            check(revoked.commit(start).status == failed.status, "divergence remains terminal");
        }
        {
            trace::Gate wrong_input(bytes, manifest, order.size());
            auto op = start;
            ++op.input;
            check(wrong_input.commit(op).status == trace::GateStatus::input_mismatch, "detect changed input");
        }
        {
            trace::Gate bad_result(bytes, manifest, order.size());
            auto op = start;
            ++op.result;
            check(bad_result.commit(op).status == trace::GateStatus::result_mismatch, "cannot fabricate a result");
        }
        trace::Gate stalled(bytes, manifest, order.size());
        check(stalled.check_progress(queue).status == trace::GateStatus::ready, "eligible task avoids false stall");
        check(stalled.check_progress({}).status == trace::GateStatus::stalled, "missing event source diagnosed");
        trace::Gate missing(bytes, manifest, order.size());
        check(missing.finish(0).status == trace::GateStatus::unconsumed_events, "reject premature completion");
    }
    {
        trace::Journal zero(manifest, 0);
        check(zero.finish(5), "empty trace for completion checks");
        trace::Gate wrong_outcome(zero.encode(), manifest, 0);
        check(wrong_outcome.finish(6).status == trace::GateStatus::outcome_mismatch, "validate final outcome");
        trace::Gate too_many(zero.encode(), manifest, 0);
        check(too_many.commit(intent()).status == trace::GateStatus::unexpected_event, "reject extra operation");
    }
    // Capture contains an invalid answer payload. The gate sees the record
    // but does not hand it to the application or pretend it committed.
    trace::Journal bad_answer(manifest, 1);
    auto op = next_operation(task_provider, 1, 0);
    op.result = 9;
    auto ticket = bad_answer.reserve();
    check(ticket && ticket->commit([&]() noexcept { return op; }) && bad_answer.finish(0), "archive invalid answer");
    trace::Gate bad(bad_answer.encode(), manifest, 1);
    const bool awaiting = true;
    const auto denied = bad.observe(op, answer_legal, &awaiting);
    check(denied.status == trace::GateStatus::illegal_observation && !denied.observation, "reject impossible answer");
    trace::Journal no_pending(manifest, 1);
    op.result = 1;
    auto captured = no_pending.reserve();
    check(captured && captured->commit([&]() noexcept { return op; }) && no_pending.finish(0), "archive answer");
    trace::Gate no_submission(no_pending.encode(), manifest, 1);
    const bool absent = false;
    const auto missing_submission = no_submission.observe(op, answer_legal, &absent);
    check(missing_submission.status == trace::GateStatus::illegal_observation && !missing_submission.observation,
          "reject valid answer in absence of matching pending request");
    trace::Gate not_virtual(bad_answer.encode(), manifest, 1);
    check(not_virtual.commit(op).status == trace::GateStatus::illegal_observation, "answer must come from virtual path");
}

int main() {
    trace::Manifest manifest{};
    manifest.back() = 7;
    check_gate(manifest);
    trace::Journal journal(manifest, 2);
    {
        auto rolled_back = journal.reserve();
        check(rolled_back.has_value(), "initial reservation");
        check(!journal.finish(0), "cannot finish with unsettled reservations");
        auto moved = std::move(*rolled_back);
        check(!rolled_back->commit(intent), "moved ticket cannot commit");
        invalid([&] { (void)journal.encode(); });
    }
    auto first = journal.reserve();
    auto second = journal.reserve();
    check(first && second && !journal.reserve(), "count reservations against cap");
    check(second->commit(intent), "commit out of reservation order");
    check(!second->commit(intent), "ticket cannot commit twice");
    const auto answer = []() noexcept {
        auto op = intent();
        op.kind = trace::Kind::answer;
        op.result = 42;
        return op;
    };
    check(first->commit(answer), "reservation can commit after saturation");
    check(!journal.reserve(), "full journal cannot reserve");
    check(journal.finish(26), "exact cap permits complete trace");
    journal.mark_incomplete();
    check(!journal.finish(99), "finished journal is immutable");
    check(journal.state() == trace::State::complete, "abort does not invalidate completed capture");
    const auto encoded = journal.encode();
    const auto decoded = trace::decode(encoded, manifest, 2);
    check(decoded.manifest == manifest && decoded.outcome == 26, "manifest and outcome round trip");
    check(decoded.events == std::vector<trace::Event>{{0, intent()}, {1, answer()}}, "exact event round trip");
    check(journal.encode() == encoded, "canonical encoding");
    for (std::size_t n = 0; n < encoded.size(); ++n) {
        invalid([&] { (void)trace::decode(std::span(encoded).first(n), manifest, 2); });
        auto corrupt = encoded;
        corrupt[n] ^= 1;
        invalid([&] { (void)trace::decode(corrupt, manifest, 2); });
    }
    auto extra = encoded;
    extra.push_back(0);
    invalid([&] { (void)trace::decode(extra, manifest, 2); });
    invalid([&] { (void)trace::decode(encoded, {}, 2); });
    invalid([&] { (void)trace::decode(encoded, manifest, 1); });

    trace::Journal empty(manifest, 0);
    check(!empty.reserve() && empty.finish(0), "zero-capacity empty terminal capture");
    check(trace::decode(empty.encode(), manifest, 0).events.empty(), "empty round trip");

    trace::Journal exhausted(manifest, 1);
    auto unpublished = exhausted.reserve();
    check(unpublished && !exhausted.reserve(), "full from outstanding reservation");
    exhausted.mark_incomplete();
    bool acted = false;
    check(!unpublished->commit([&]() noexcept { acted = true; return intent(); }), "incomplete rejects commit");
    check(!acted && !exhausted.reserve() && !exhausted.finish(0), "no mutation or finish after abort");
    invalid([&] { (void)exhausted.encode(); });

    auto orphan = [&] {
        trace::Journal short_lived(manifest, 1);
        return short_lived.reserve();
    }();
    check(orphan.has_value(), "reservation survives wrapper retirement");
    check(!orphan->commit([&]() noexcept { acted = true; return intent(); }), "retired ticket rejects commit");
    check(!acted, "retired ticket does not publish");
    {
        auto rollback = [&] {
            trace::Journal short_lived(manifest, 1);
            return short_lived.reserve();
        }();
        check(rollback.has_value(), "outstanding ticket can be destroyed after owner");
    }

    for (unsigned round = 0; round < 24; ++round) {
        auto retiring = std::make_unique<trace::Journal>(manifest, 2);
        auto racing = retiring->reserve();
        auto after = retiring->reserve();
        check(racing && after, "reserve before retirement race");
        std::atomic<bool> start = false;
        std::thread peer([&, ticket = std::move(*racing)]() mutable {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            bool published = false;
            const bool committed = ticket.commit([&]() noexcept { published = true; return intent(); });
            check(committed == published, "retirement race has one authoritative outcome");
        });
        start.store(true, std::memory_order_release);
        retiring.reset();
        check(!after->commit(intent), "retirement linearizes before reset returns");
        peer.join();
    }

    auto oversized_count = encoded;
    std::fill_n(oversized_count.begin() + 8 + manifest.size(), 8, std::uint8_t{255});
    invalid([&] { (void)trace::decode(oversized_count, manifest, std::numeric_limits<std::size_t>::max()); });
    bool rejected_capacity = false;
    try {
        trace::Journal oversized(manifest, std::numeric_limits<std::size_t>::max());
    } catch (const std::length_error&) {
        rejected_capacity = true;
    }
    check(rejected_capacity, "journal rejects impossible capacity before allocation");

    constexpr unsigned workers = 6, events_per_worker = 2'000;
    constexpr unsigned capacity = workers * events_per_worker;
    trace::Journal concurrent(manifest, capacity);
    std::uint64_t value = 0; // Protected by the journal linearization.
    std::atomic<unsigned> ready = 0;
    std::array<std::thread, workers> threads;
    for (unsigned worker = 0; worker < workers; ++worker) {
        threads[worker] = std::thread([&, worker] {
            ++ready;
            while (ready < workers) std::this_thread::yield();
            for (unsigned occurrence = 0; occurrence < events_per_worker; ++occurrence) {
                auto ticket = concurrent.reserve();
                check(ticket.has_value(), "space for each concurrent reservation");
                check(ticket->commit([&]() noexcept {
                    const auto previous = value++;
                    return trace::Operation{worker, 1, occurrence, 0, 1, previous, trace::Kind::shared, 0};
                }), "concurrent commit");
            }
        });
    }
    for (auto& thread : threads) thread.join();
    check(!concurrent.reserve() && concurrent.finish(value), "complete concurrent full capture");
    const auto all = trace::decode(concurrent.encode(), manifest, capacity);
    check(all.events.size() == capacity && all.outcome == capacity, "no loss at capacity");
    std::array<unsigned, workers> occurrences{};
    for (const auto& [sequence, op] : all.events) {
        check(sequence == op.result, "sequence agrees with transition order");
        check(op.task < workers && op.occurrence == occurrences[op.task]++, "each operation recorded once");
    }
    for (const auto count : occurrences) check(count == events_per_worker, "every task reached its final event");
}
