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

neura::nvr::Image collection_schema() {
    using namespace neura::nvr;
    Image schema;
    // Node { uint64, List<Array<Node>>, Array<uint64> }
    schema.types = {{TypeKind::Unsigned, 64, 0}, {TypeKind::Object, 0, 0},
                    {TypeKind::List, 0, 3}, {TypeKind::Array, 0, 1},
                    {TypeKind::Array, 0, 0}};
    schema.layouts = {{absent, {0, 2, 4}, {}}};
    return schema;
}

void validates_exact_schema_and_publication_capacity() {
    auto bad = collection_schema();
    bad.types[4].kind = neura::nvr::TypeKind::Aggregate;
    rejected([&] { SharedHeapProof unsupported(bad, 1, 1, 4, 32); });
    bad = collection_schema();
    bad.layouts[0].parent = 0;
    rejected([&] { SharedHeapProof invalid(bad, 1, 1, 4, 32); });
    bad = collection_schema();
    bad.types[2].reference = 123;
    rejected([&] { SharedHeapProof malformed(bad, 1, 1, 4, 32); });

    auto schema = collection_schema();
    SharedHeapProof world(schema, 1, 1, 4, 32);
    schema.layouts.clear(); // ownership of the verified schema is immutable
    auto owner = world.start(0);
    CHECK(owner);
    const auto first = owner->allocate(1).value();
    const auto second = owner->allocate(2).value();
    const auto token = owner->publish(first).value();
    CHECK(!owner->publish(second)); // no slot: must not partially freeze
    owner->set_scalar(second, 12);
    CHECK(owner->scalar(second) == 12);
    CHECK(owner->revoke(token) && !owner->revoke(token));
    CHECK(!owner->import(token));
    rejected([&] { owner->set_scalar(first, 10); }); // revoke never thaws
}

void publication_and_collection_compete_across_mutators() {
    SharedHeapProof world(collection_schema(), 2, 2, 8, 32);
    std::optional<SharedHeapProof::Publication> shared;
    std::latch active(2), requested(1), posted(1), imported(1), second_epoch(1);
    std::thread publisher([&] {
        auto write = world.start(0);
        CHECK(write);
        const auto top = write->allocate(11).value();
        const auto descendant = write->allocate(53).value();
        const auto list = write->collection(2, 2).value();
        const auto ary = write->collection(3, 1).value();
        const auto scalars = write->collection(4, 2).value();
        write->put_child(top, 1, list);
        write->put_child(top, 2, scalars);
        write->put_child(list, 0, ary);
        write->put_child(ary, 0, descendant);
        write->put_child(descendant, 1, list); // discover and freeze a typed cycle
        write->put_scalar(scalars, 0, 101);
        write->put_scalar(scalars, 1, 99999); // not a handle, despite nonzero bits
        rejected([&] { write->put_child(list, 1, top); });
        rejected([&] { write->put_scalar(top, 1, 99); });
        active.count_down();
        requested.wait();
        shared = write->publish(top);
        CHECK(shared);
        rejected([&] { write->set_scalar(descendant, 0); });
        rejected([&] { write->put_child(list, 1, ary); });
        rejected([&] { write->put_scalar(scalars, 1, 0); });
        for (const auto object : {top, descendant, list, ary, scalars}) write->drop(object);
        posted.count_down();
    });

    std::thread reader([&] {
        auto read = world.start(1);
        CHECK(read);
        const auto garbage = read->allocate(77).value();
        read->drop(garbage);
        active.count_down();
        posted.wait();
        // Only the global ticket can keep the frozen graph alive in this
        // epoch: neither worker publishes application roots.
        CHECK(read->poll());
        const auto top = read->import(shared.value()).value();
        const auto list = read->root_child(top, 1).value();
        const auto ary = read->root_child(list, 0).value();
        const auto descendant = read->root_child(ary, 0).value();
        const auto scalars = read->root_child(top, 2).value();
        CHECK(read->scalar(descendant) == 53 && read->get_scalar(scalars, 1) == 99999);
        CHECK(!read->root_child(list, 1)); // initialized nil
        CHECK(read->revoke(shared.value()) && !read->import(shared.value()));
        rejected([&] { read->set_scalar(descendant, 1); });
        imported.count_down();
        second_epoch.wait();
        CHECK(read->poll()); // imported roots, not the ticket, own this epoch
        CHECK(read->scalar(top) == 11 && read->scalar(descendant) == 53);
    });

    active.wait();
    const auto first = world.request().value();
    requested.count_down();
    SharedHeapProof::Collection initial{};
    std::thread collector([&] { initial = world.collect(first); });
    collector.join();
    CHECK(initial.status == Status::Completed && initial.reclaimed == 1);
    imported.wait();
    const auto second = world.request().value();
    second_epoch.count_down();
    const auto live = world.collect(second);
    CHECK(live.status == Status::Completed && live.reclaimed == 0);
    publisher.join();
    reader.join();
    const auto final = world.collect(world.request().value());
    CHECK(final.status == Status::Completed && final.reclaimed == 5);
}

int main() {
    validates_exact_schema_and_publication_capacity();
    for (auto i = 0; i != 100; ++i) {
        actual_heap_two_mutators_migrate_and_collect();
        cancelled_collection_cannot_reclaim();
        publication_and_collection_compete_across_mutators();
    }
}
