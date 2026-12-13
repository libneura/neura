// Standalone command:
// c++ -std=c++20 -pthread -Isrc src/nvm/{mutator_rendezvous,rendezvous_roots,shared_heap_proof}.cpp tests/concurrency/shared-heap-proof.cpp -o /tmp/shared-heap-proof
#include "nvm/shared_heap_proof.hpp"

#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <latch>
#include <stdexcept>
#include <thread>

#define CHECK(expr) do { \
    if (!(expr)) { std::cerr << "line " << __LINE__ << ": " << #expr << '\n'; std::abort(); } \
} while (false)

using neura::nvm::SharedHeapProof;
using Status = neura::nvm::RendezvousRoots::Collect;

template<class Action>
void rejected(Action&& action) {
    try {
        action();
    } catch (const std::logic_error&) {
        return;
    }
    CHECK(false);
}

void actual_heap_two_mutators_migrate_and_collect() {
    SharedHeapProof world(2, 2, 3, 32);
    std::array<std::optional<SharedHeapProof::Object>, 2> parents;
    std::optional<SharedHeapProof::Continuation> parked;
    std::latch initialized(2), requested(1), collector_starting(1), release_guard(1), parked_published(1);
    std::atomic<bool> collected = false;
    auto mutate = [&](std::size_t worker) {
        auto mutator = world.start(worker);
        CHECK(mutator);
        const auto parent = mutator->allocate(11 + worker).value();
        const auto child = mutator->allocate(21 + worker).value();
        const auto garbage = mutator->allocate(99).value();
        CHECK(!mutator->allocate(0)); // bounded registration capacity
        mutator->set_child(parent, child);
        mutator->set_child(child, parent); // test a reachable cyclic graph
        mutator->drop(child);
        mutator->drop(garbage);
        rejected([&] { (void)mutator->scalar(child); });
        parents[worker] = parent;
        initialized.arrive_and_wait();
        rejected([&] { mutator->set_child(parent, parents[1 - worker].value()); });
        mutator->set_scalar(parent, 31 + worker);
        requested.wait();
        if (worker == 0) {
            parked = mutator->park();
            CHECK(parked);
            parked_published.count_down();
            rejected([&] { (void)mutator->scalar(parent); });
        } else {
            // Still owns its mutator guard while the collector is requesting
            // exclusivity; its worker has not published/acknowledged yet.
            release_guard.wait();
            mutator->set_scalar(parent, 42);
            CHECK(mutator->poll());
            CHECK(mutator->scalar(parent) == 42 && mutator->child_scalar(parent) == 22);
            mutator->drop(parent);
        }
    };

    std::thread a(mutate, 0), b(mutate, 1);
    initialized.wait();
    const auto epoch = world.request().value();
    std::thread collector([&] {
        collector_starting.count_down();
        const auto result = world.collect(epoch);
        CHECK(result.status == Status::Completed && result.reclaimed == 2);
        collected.store(true, std::memory_order_release);
    });
    requested.count_down();
    parked_published.wait();
    collector_starting.wait();
    CHECK(!collected.load(std::memory_order_acquire));
    release_guard.count_down();
    a.join();
    b.join();
    collector.join();

    // The parked task's root and its unregistered child migrate to worker 1.
    std::optional<SharedHeapProof::Continuation> twice_parked;
    std::thread next([&] {
        auto moved = world.resume(1, parked.value());
        CHECK(moved);
        CHECK(moved->scalar(parents[0].value()) == 31 && moved->child_scalar(parents[0].value()) == 21);
        rejected([&] { (void)moved->scalar(parents[1].value()); });
        twice_parked = moved->park();
    });
    next.join();
    CHECK(twice_parked && *twice_parked != *parked);
    CHECK(!world.resume(0, *parked));
    const auto middle = world.collect(world.request().value());
    CHECK(middle.status == Status::Completed && middle.reclaimed == 2);
    {
        auto moved = world.resume(0, *twice_parked);
        CHECK(moved && moved->child_scalar(parents[0].value()) == 21);
        moved->drop(parents[0].value());
    }
    const auto final = world.collect(world.request().value());
    CHECK(final.status == Status::Completed && final.reclaimed == 2);
    world.stop();
    CHECK(!world.start(0) && !world.resume(1, *twice_parked));
}

void cancelled_collection_cannot_reclaim() {
    SharedHeapProof world(1, 1, 1, 4);
    std::latch allocated(1), cancelled(1), collector_starting(1);
    std::thread worker([&] {
        auto mutator = world.start(0);
        CHECK(mutator);
        const auto one = mutator->allocate(1).value();
        allocated.count_down();
        cancelled.wait();
        CHECK(mutator->poll() && mutator->scalar(one) == 1);
        mutator->drop(one);
    });
    allocated.wait();
    const auto epoch = world.request().value();
    std::thread collector([&] {
        collector_starting.count_down();
        const auto result = world.collect(epoch);
        CHECK(result.status == Status::NoLease && result.reclaimed == 0);
    });
    collector_starting.wait();
    CHECK(world.cancel(epoch));
    cancelled.count_down();
    worker.join();
    collector.join();
    const auto final = world.collect(world.request().value());
    CHECK(final.status == Status::Completed && final.reclaimed == 1);
}

int main() {
    for (auto i = 0; i != 100; ++i) {
        actual_heap_two_mutators_migrate_and_collect();
        cancelled_collection_cannot_reclaim();
    }
}
