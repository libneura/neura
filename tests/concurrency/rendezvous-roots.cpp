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

int main() {
    oversized_and_expired_fail_without_sweep();
    for (unsigned i = 0; i < 100; ++i) preserves_active_parked_and_external_graph();
}
