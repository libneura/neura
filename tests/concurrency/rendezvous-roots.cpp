// Standalone: c++ -std=c++20 -pthread -Isrc src/nvm/{mutator_rendezvous,rendezvous_roots}.cpp tests/concurrency/rendezvous-roots.cpp -o /tmp/neura-roots-test
#include "nvm/rendezvous_roots.hpp"

#include <array>
#include <cstdlib>
#include <iostream>
#include <latch>
#include <thread>

#define CHECK(expr) do { \
    if (!(expr)) { std::cerr << "line " << __LINE__ << ": " << #expr << '\n'; std::abort(); } \
} while (false)

using neura::nvm::EntryKind;
using neura::nvm::Heap;
using neura::nvm::RendezvousRoots;
using Root = RendezvousRoots::Root;
using Result = RendezvousRoots::Collect;

constexpr auto no_globals = [] { return std::span<const Root>{}; };

// Test layout 1: one reference field. Test layout 2: no references.
// Only the allocation, mark, and sweep primitives are actual Heap
// implementation; the production NVM tracer has additional root kinds.
void mark(Heap& heap, std::uint64_t handle) {
    const auto object = heap.find(handle);
    CHECK(object);
    if (heap.mark(handle, object) && heap.type(object) == 1) {
        constexpr std::size_t positions[] = {0};
        heap.visit_fields(object, positions, [&](auto bits) { if (bits != 0) mark(heap, bits); });
    }
}

void mark_and_sweep(Heap& heap, std::span<const Root> workers, std::span<const Root> others) {
    for (const auto& root : others) mark(heap, root.handle);
    for (const auto& root : workers) mark(heap, root.handle);
    heap.sweep([](auto, auto) {});
}

void preserves_active_parked_and_external_graph() {
    Heap heap;
    const auto root = heap.create_object(1, 1);
    const auto child = heap.create_object(2, 0);
    const auto sleeping = heap.create_object(2, 0);
    const auto global = heap.create_object(2, 0);
    const auto unreachable = heap.create_object(2, 0);
    heap.set_field(heap.find(root), 0, child);
    RendezvousRoots roots(2, 1);
    std::latch active(2), requested(1);
    std::thread running([&] {
        CHECK(roots.enter(0));
        const std::array view{Root{root, 1, EntryKind::Object}};
        active.count_down();
        requested.wait();
        CHECK(roots.poll(0, view) == RendezvousRoots::Poll::Continue);
        CHECK(heap.find(root) && heap.find(child));
        roots.finish(0);
    });
    std::thread parking([&] {
        CHECK(roots.enter(1));
        const std::array view{Root{sleeping, 2, EntryKind::Object}};
        active.count_down();
        requested.wait();
        CHECK(roots.park(1, view));
    });
    active.wait();
    const auto epoch = roots.request().value();
    requested.count_down();
    const std::array others{Root{global, 2, EntryKind::Object}};
    const auto supply = [&] { return std::span<const Root>(others); };
    CHECK(roots.collect(epoch, heap, supply, mark_and_sweep) == Result::Completed);
    running.join();
    parking.join();
    CHECK(heap.find(sleeping) && heap.find(global) && !heap.find(unreachable));
    CHECK(roots.collect(epoch, heap, supply, mark_and_sweep) == Result::NoLease);

    CHECK(roots.collect(roots.request().value(), heap, supply, mark_and_sweep) == Result::Completed);
    CHECK(heap.find(sleeping) && heap.find(global) && !heap.find(root) && !heap.find(child));
    CHECK(roots.enter(1));
    roots.finish(1);
    CHECK(roots.collect(roots.request().value(), heap, no_globals, mark_and_sweep) == Result::Completed);
    CHECK(!heap.find(sleeping) && !heap.find(global));
    roots.stop();
    CHECK(!roots.enter(0));
}

void oversized_and_expired_fail_without_sweep() {
    Heap heap;
    const auto keep = heap.create_object(2, 0);
    const auto transient = heap.create_object(2, 0);
    RendezvousRoots roots(1, 1);
    const std::array large{Root{keep, 2, EntryKind::Object}, Root{transient, 2, EntryKind::Object}};
    CHECK(roots.enter(0));
    const auto epoch = roots.request().value();
    CHECK(!roots.park(0, large));
    CHECK(roots.collect(epoch, heap, no_globals, mark_and_sweep) == Result::NoLease);
    const auto again = roots.request().value();
    CHECK(roots.poll(0, large) == RendezvousRoots::Poll::RootsTooLarge);
    CHECK(roots.collect(again, heap, no_globals, mark_and_sweep) == Result::NoLease);
    CHECK(heap.find(keep) && heap.find(transient));

    const std::array wrong_type{Root{keep, 1, EntryKind::Object}};
    CHECK(roots.park(0, wrong_type));
    bool swept = false;
    auto checked_sweep = [&](auto& h, auto worker, auto extra) {
        swept = true;
        mark_and_sweep(h, worker, extra);
    };
    CHECK(roots.collect(roots.request().value(), heap, no_globals, checked_sweep) == Result::InvalidRoot);
    CHECK(!swept && heap.find(keep) && heap.find(transient));

    CHECK(roots.enter(0));
    roots.finish(0);
    CHECK(roots.collect(roots.request().value(), heap, no_globals, mark_and_sweep) == Result::Completed);
    CHECK(!heap.find(keep) && !heap.find(transient));
    CHECK(roots.enter(0));
    CHECK(roots.park(0, std::span(large).first(1)));
    CHECK(roots.collect(roots.request().value(), heap, no_globals, checked_sweep) == Result::InvalidRoot);
    CHECK(!swept);
}

void migrates_only_live_task_owned_publications() {
    Heap heap;
    const auto parent = heap.create_object(1, 1);
    const auto child = heap.create_object(2, 0);
    const auto garbage = heap.create_object(2, 0);
    heap.set_field(heap.find(parent), 0, child);
    const std::array view{Root{parent, 1, EntryKind::Object}};
    const std::array oversized{Root{parent, 1, EntryKind::Object}, Root{child, 2, EntryKind::Object}};
    RendezvousRoots roots(2, 1, 1);
    CHECK(roots.enter(0));
    const auto task = roots.bind_task(0).value();
    const auto denied_epoch = roots.request().value();
    CHECK(!roots.park_task(0, task, oversized));
    CHECK(roots.collect(denied_epoch, heap, no_globals, mark_and_sweep) == Result::NoLease);
    const auto first = roots.park_task(0, task, view).value();
    CHECK(roots.enter(0)); // publishing worker can execute unrelated work
    CHECK(!roots.bind_task(0)); // task table full: the parked packet still owns its slot
    roots.finish(0);
    CHECK(roots.collect(roots.request().value(), heap, no_globals, mark_and_sweep) == Result::Completed);
    CHECK(heap.find(parent) && heap.find(child) && !heap.find(garbage));

    std::latch claiming(1), request_started(1);
    std::thread aborting([&] {
        CHECK(roots.claim_task(1, first));
        std::array copied{Root{0, 0, EntryKind::Array}};
        CHECK(!roots.snapshot_claim(1, first, std::span(copied).first(0)));
        CHECK(copied[0].handle == 0 && copied[0].kind == EntryKind::Array);
        auto stale = first;
        --stale.version;
        bool stale_rejected = false;
        try {
            (void)roots.snapshot_claim(1, stale, copied);
        } catch (const std::logic_error&) {
            stale_rejected = true;
        }
        CHECK(stale_rejected && copied[0].handle == 0);
        CHECK(roots.snapshot_claim(1, first, copied) == 1);
        CHECK(copied[0].handle == parent && copied[0].heap_type == 1 && copied[0].kind == EntryKind::Object);
        claiming.count_down();
        request_started.wait();
        bool refused = false;
        try {
            (void)roots.poll(1, std::span<const Root>{});
        } catch (const std::logic_error&) {
            refused = true;
        }
        CHECK(refused); // cannot acknowledge an incomplete restoration
        roots.abort_claim(1, first);
    });
    claiming.wait();
    const auto during_claim = roots.request().value();
    request_started.count_down();
    CHECK(roots.collect_exact(during_claim, heap, std::span(&first, 1), no_globals, mark_and_sweep) == Result::Completed);
    aborting.join();
    CHECK(heap.find(parent) && heap.find(child));

    std::optional<RendezvousRoots::ContinuationKey> second;
    std::latch confirmed(1), root_scan(1);
    std::thread destination([&] {
        CHECK(roots.claim_task(1, first));
        CHECK(heap.find(parent));
        roots.confirm_claim(1, first);
        confirmed.count_down();
        root_scan.wait();
        CHECK(roots.poll(1, view) == RendezvousRoots::Poll::Continue);
        second = roots.park_task(1, task, view);
    });
    confirmed.wait();
    const auto transitioned = roots.request().value();
    root_scan.count_down();
    CHECK(roots.collect(transitioned, heap, no_globals, mark_and_sweep) == Result::Completed);
    destination.join();
    CHECK(second && *second != first);
    CHECK(!roots.claim_task(0, first));
    CHECK(heap.find(parent) && heap.find(child));
    CHECK(roots.claim_task(0, *second));
    roots.confirm_claim(0, *second);
    roots.finish(0);
    CHECK(roots.collect(roots.request().value(), heap, no_globals, mark_and_sweep) == Result::Completed);
    CHECK(!heap.find(parent) && !heap.find(child));

    CHECK(roots.enter(0));
    const auto reused = roots.bind_task(0).value();
    CHECK(task.slot == reused.slot && task.task != reused.task);
    const auto third = roots.park_task(0, reused, std::span<const Root>{}).value();
    CHECK(!roots.claim_task(0, *second));
    RendezvousRoots unrelated(2, 1, 1);
    CHECK(unrelated.enter(0));
    const auto other = unrelated.bind_task(0).value();
    const auto other_packet = unrelated.park_task(0, other, std::span<const Root>{}).value();
    CHECK(!unrelated.claim_task(0, third) && !roots.claim_task(0, other_packet));
    roots.stop();
    CHECK(!roots.claim_task(0, third));
}

void one_claim_for_a_publication() {
    RendezvousRoots roots(2, 1, 1);
    CHECK(roots.enter(0));
    const auto key = roots.park_task(0, roots.bind_task(0).value(), std::span<const Root>{}).value();
    std::latch attempted(2);
    auto race = [&](std::size_t worker) {
        const bool won = roots.claim_task(worker, key);
        attempted.arrive_and_wait();
        if (won) {
            roots.confirm_claim(worker, key);
            roots.finish(worker);
        }
        return won;
    };
    bool winner = false;
    std::thread a([&] { winner = race(0); });
    const bool other = race(1);
    a.join();
    CHECK(winner != other);
}

void exact_inventory_refuses_stale_or_untracked_roots() {
    Heap heap;
    const auto root_a = heap.create_object(1, 1);
    const auto child = heap.create_object(2, 0);
    const auto root_b = heap.create_object(2, 0);
    const auto live = heap.create_object(2, 0);
    const auto provider = heap.create_object(2, 0);
    const auto garbage = heap.create_object(2, 0);
    heap.set_field(heap.find(root_a), 0, child);
    const std::array a{Root{root_a, 1, EntryKind::Object}};
    const std::array b{Root{root_b, 2, EntryKind::Object}};
    const std::array active{Root{live, 2, EntryKind::Object}};
    const std::array authority{Root{provider, 2, EntryKind::Object}};
    RendezvousRoots roots(2, 1, 2);
    CHECK(roots.enter(0));
    const auto task_a = roots.bind_task(0).value();
    const auto prior = roots.park_task(0, task_a, a).value();
    CHECK(roots.enter(0));
    const auto task_b = roots.bind_task(0).value();
    const auto parked_b = roots.park_task(0, task_b, b).value();

    std::optional<RendezvousRoots::ContinuationKey> republished;
    std::thread migrating([&] {
        CHECK(roots.claim_task(1, prior));
        roots.confirm_claim(1, prior);
        republished = roots.park_task(1, task_a, a);
    });
    migrating.join();
    CHECK(republished && republished->task == prior.task && republished->version == prior.version + 1);

    unsigned supplied = 0, swept = 0;
    const auto supply = [&] { ++supplied; return std::span<const Root>(authority); };
    const auto trace = [&](Heap& h, auto worker, auto extra) {
        ++swept;
        mark_and_sweep(h, worker, extra);
    };
    const auto deny = [&](std::span<const RendezvousRoots::ContinuationKey> set) {
        const auto epoch = roots.request().value();
        CHECK(roots.collect_exact(epoch, heap, set, supply, trace) == Result::WrongParkedInventory);
        CHECK(roots.collect_exact(epoch, heap, set, supply, trace) == Result::NoLease);
        CHECK(!supplied && !swept);
        CHECK(heap.find(root_a) && heap.find(child) && heap.find(root_b) && heap.find(live) &&
              heap.find(provider) && heap.find(garbage));
    };
    CHECK(republished->task.slot < parked_b.task.slot);
    const std::array exact{*republished, parked_b};
    deny(std::span(exact).first(1));
    deny(std::array{parked_b, parked_b});
    deny(std::array{prior, parked_b});
    deny(std::array{parked_b, *republished}); // Misordered exact keys are not a closed set.
    deny(std::array{*republished, parked_b, *republished});
    auto foreign = *republished;
    foreign.task.run ^= 1;
    deny(std::array{foreign, parked_b});
    CHECK(roots.enter(0));
    CHECK(roots.park(0, active));
    deny(exact); // Unnamed worker-park is not an exact continuation.
    CHECK(roots.enter(0));
    roots.finish(0);

    // The exact parked inventory is not a substitute for the running
    // worker's acknowledgement or the canonical provider-conversion roots.
    std::latch entered(1), requested(1);
    std::thread running([&] {
        CHECK(roots.enter(1));
        entered.count_down();
        requested.wait();
        CHECK(roots.poll(1, active) == RendezvousRoots::Poll::Continue);
        roots.finish(1);
    });
    entered.wait();
    const auto epoch = roots.request().value();
    requested.count_down();
    CHECK(roots.collect_exact(epoch, heap, exact, supply, trace) == Result::Completed);
    running.join();
    CHECK(supplied == 1 && swept == 1);
    CHECK(heap.find(root_a) && heap.find(child) && heap.find(root_b) && heap.find(live) &&
          heap.find(provider) && !heap.find(garbage));

    for (const auto& packet : exact) {
        CHECK(roots.claim_task(0, packet));
        roots.confirm_claim(0, packet);
        roots.finish(0);
    }
    CHECK(roots.collect_exact(roots.request().value(), heap, {}, no_globals, mark_and_sweep) == Result::Completed);
    CHECK(!heap.find(root_a) && !heap.find(child) && !heap.find(root_b) && !heap.find(live) && !heap.find(provider));
}

int main() {
    oversized_and_expired_fail_without_sweep();
    for (unsigned i = 0; i < 100; ++i) {
        preserves_active_parked_and_external_graph();
        migrates_only_live_task_owned_publications();
        one_claim_for_a_publication();
        exact_inventory_refuses_stale_or_untracked_roots();
    }
}
