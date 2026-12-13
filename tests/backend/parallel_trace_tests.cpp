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

int main() {
    trace::Manifest manifest{};
    manifest.back() = 7;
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
