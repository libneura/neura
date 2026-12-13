// Standalone: c++ -std=c++20 -pthread -Isrc src/nvm/mutator_rendezvous.cpp tests/concurrency/mutator-rendezvous.cpp -o /tmp/neura-rendezvous-test
#include "nvm/mutator_rendezvous.hpp"

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <latch>
#include <stdexcept>
#include <thread>
#include <utility>

using neura::nvm::MutatorRendezvous;

#define CHECK(expr) do { \
    if (!(expr)) { std::cerr << "line " << __LINE__ << ": " << #expr << '\n'; std::abort(); } \
} while (false)

void roots_from_safepoint_and_leave() {
    MutatorRendezvous world(3);
    std::latch registered(2), requested(1), collecting(1), resume(1);
    int running_root = 0;
    int parked_root = 0;
    // Worker 2 stays outside managed execution and is not waited upon.
    std::thread running([&] {
        CHECK(world.enter(0));
        registered.count_down();
        requested.wait();
        running_root = 17;
        CHECK(world.poll(0));
        CHECK(running_root == 27);
        world.leave(0);
    });
    std::thread parked([&] {
        CHECK(world.enter(1));
        registered.count_down();
        requested.wait();
        parked_root = 23;
        world.leave(1);
    });
    registered.wait();
    auto epoch = world.request().value();
    CHECK(!world.request());
    requested.count_down();
    std::thread collector([&] {
        auto lease = world.acquire(epoch);
        CHECK(lease);
        auto moved = std::move(*lease);
        CHECK(running_root == 17 && parked_root == 23);
        running_root = 27;
        collecting.count_down();
        resume.wait();
        CHECK(!world.cancel(epoch));
    });
    collecting.wait();
    std::thread arriving([&] {
        CHECK(world.enter(2));
        CHECK(running_root == 27);
        world.leave(2);
    });
    resume.count_down();
    collector.join();
    running.join();
    parked.join();
    arriving.join();
}

void cancelled_and_stale_epochs() {
    MutatorRendezvous world(1);
    CHECK(world.enter(0));
    const auto first = world.request().value();
    bool self_collector_rejected = false;
    try {
        (void)world.acquire(first);
    } catch (const std::logic_error&) {
        self_collector_rejected = true;
    }
    CHECK(self_collector_rejected);
    std::thread collector([&] { CHECK(!world.acquire(first)); });
    CHECK(world.cancel(first));
    collector.join();

    auto second = world.request().value();
    CHECK(second != first);
    CHECK(!world.acquire(first) && !world.cancel(first));
    MutatorRendezvous independent(1);
    const auto elsewhere = independent.request().value();
    CHECK(!world.cancel(elsewhere));
    CHECK(!independent.acquire(second));
    CHECK(independent.acquire(elsewhere));
    std::thread stopped_wait([&] { CHECK(!world.acquire(second)); });
    world.stop();
    stopped_wait.join();
    CHECK(!world.poll(0));
    CHECK(!world.request() && !world.enter(0));
}

void shutdown_does_not_revoke_lease() {
    MutatorRendezvous world(2);
    std::latch active(1), requested(1);
    int collector_result = 0;
    std::thread mutator([&] {
        CHECK(world.enter(0));
        active.count_down();
        requested.wait();
        CHECK(!world.poll(0));
        CHECK(collector_result == 23);
    });
    active.wait();
    auto epoch = world.request().value();
    requested.count_down();
    {
        auto lease = world.acquire(epoch);
        CHECK(lease);
        world.stop();
        CHECK(!world.enter(1));
        CHECK(!world.cancel(epoch));
        CHECK(!world.request());
        collector_result = 23;
    }
    mutator.join();
}

void moved_collection_outlives_wrapper() {
    auto world = std::make_unique<MutatorRendezvous>(1);
    // Publish and park before the collector. No wrapper API call survives
    // retirement; the caller still owns the published root.
    CHECK(world->enter(0));
    int root = 37;
    world->leave(0);
    auto acquired = world->acquire(world->request().value());
    CHECK(acquired);
    std::latch retired(1);
    std::thread collector([lease = std::move(*acquired), &retired, &root] {
        retired.wait();
        CHECK(root == 37);
        root = 73;
        // Final lease release dereferences only stable shared state.
    });
    world->stop();
    world.reset();
    retired.count_down();
    collector.join();
    CHECK(root == 73);
}

void wrapper_and_lease_release_can_race() {
    auto world = std::make_unique<MutatorRendezvous>(1);
    auto acquired = world->acquire(world->request().value());
    CHECK(acquired);
    std::latch race(2);
    std::thread collector([lease = std::move(*acquired), &race] {
        race.arrive_and_wait();
    });
    race.arrive_and_wait();
    world.reset();
    collector.join();
}

void collection_has_one_owner() {
    MutatorRendezvous world(1);
    const auto epoch = world.request().value();
    std::atomic<unsigned> owners = 0;
    std::latch ready(2);
    const auto claim = [&] {
        ready.arrive_and_wait();
        if (world.acquire(epoch)) ++owners;
    };
    std::thread a(claim), b(claim);
    a.join();
    b.join();
    CHECK(owners == 1);
}

int main() {
    cancelled_and_stale_epochs();
    shutdown_does_not_revoke_lease();
    moved_collection_outlives_wrapper();
    for (unsigned i = 0; i < 100; ++i) {
        roots_from_safepoint_and_leave();
        collection_has_one_owner();
        wrapper_and_lease_release_can_race();
    }
}
