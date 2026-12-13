#include "nvm/private_heap_read_gate.hpp"

#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <latch>
#include <thread>

namespace {
using namespace neura;
using namespace nvm;

void check(bool condition, const char* message) {
    if (condition) return;
    std::cerr << message << '\n';
    std::abort();
}
}

int main() {
    nvr::Image image;
    image.types = {{nvr::TypeKind::Unsigned, 64, 0}, {nvr::TypeKind::Array, 0, 0}};
    const std::array<std::uint64_t, 2> first{7, 91}, second{11, 62}, global{8, 4}, trash{9, 3};
    Heap heap;
    const auto make = [&](const auto& words) { return heap.create_collection(EntryKind::Array, 1, ElementWidth::W8, words); };
    const auto a = make(first), b = make(second), g = make(global), unreachable = make(trash);
    const std::array<ManagedRoot, 1> a_roots{{{a, 1, EntryKind::Array}}};
    const std::array<ManagedRoot, 1> b_roots{{{b, 1, EntryKind::Array}}};
    const std::array<ManagedRoot, 1> globals{{{g, 1, EntryKind::Array}}};

    ParallelWorkers native(2, 2, ParallelWorkers::Ownership::StrictClaims);
    PrivateHeapReadGate gate(heap, native, image, 2, 2);
    std::latch initial_a(1), parked_b(1), borrowing_a(1), release_a(1), collected(1), migrated_b(1);
    std::atomic<bool> borrow_released = false;
    std::optional<PrivateHeapReadGate::Parked> parked;
    std::optional<PrivateHeapReadGate::Epoch> epoch;

    check(native.submit(0).has_value(), "first task cannot enter native queue");
    std::jthread reader([&] {
        const auto claim = native.take_claim(0);
        check(claim && claim->task().payload == 0 && gate.begin(0, *claim, a_roots), "first task did not publish roots");
        initial_a.count_down();
        parked_b.wait();
        {
            const auto unavailable = gate.borrow(0, *claim);
            check(unavailable.has_value(), "first private heap borrow was not admitted");
        }
        {
            auto borrow = gate.borrow(0, *claim);
            check(borrow.has_value(), "second private heap borrow was not admitted");
            check(!gate.poll(0, *claim) && !gate.park(0, *claim) && !gate.finish(0, *claim),
                  "could suspend or release custody during a borrow");
            borrowing_a.count_down();
            release_a.wait();
            const auto read = borrow->load(a, 1, 1);
            check(read.status == PrivateHeapReadGate::Status::Read && read.bits == first[1], "wrong live first array word");
            check(borrow->load(a, 1, 0).status == PrivateHeapReadGate::Status::Refused,
                  "borrow could be used twice");
        }
        borrow_released.store(true, std::memory_order_release);
        check(!gate.borrow(0, *claim), "pending collection admitted a new borrow");
        check(epoch && gate.collect(*epoch, [&] { return std::span<const ManagedRoot>(globals); },
              [](Heap&, auto, auto) { check(false, "an active reader acquired the collector lease"); }) ==
              PrivateHeapReadGate::Collect::NoLease, "an active reader waited as collector");
        check(gate.poll(0, *claim), "first reader could not acknowledge the collection");
        collected.wait();
        auto bounds = gate.borrow(0, *claim);
        check(bounds && bounds->load(a, 1, 99).status == PrivateHeapReadGate::Status::Bounds,
              "checked live load did not preserve index bounds");
        bounds.reset();
        check(gate.finish(0, *claim) && native.complete_claim(0, *claim), "first task did not release root custody");

        const auto resumed = native.take_claim(0);  // peer takes worker 1's yielded continuation
        check(resumed && resumed->task().payload == 1 && parked && gate.resume(0, *resumed, *parked),
              "peer did not restore the parked root packet");
        check(!gate.resume(0, *resumed, *parked), "parked packet was admitted twice");
        auto borrow = gate.borrow(0, *resumed);
        check(borrow.has_value(), "restored root did not get a borrow");
        const auto read = borrow->load(b, 1, 0);
        check(read.status == PrivateHeapReadGate::Status::Read && read.bits == second[0],
              "parked receiver lost live backing across collection and migration");
        borrow.reset();
        check(gate.finish(0, *resumed) && native.complete_claim(0, *resumed),
              "restored task did not release root custody");
        migrated_b.count_down();
    });

    initial_a.wait();
    check(native.submit(1).has_value(), "second task cannot enter native queue");
    std::jthread peer([&] {
        const auto claim = native.take_claim(1);
        check(claim && claim->task().payload == 1 && gate.begin(1, *claim, b_roots), "second task did not publish roots");
        auto borrow = gate.borrow(1, *claim);
        check(borrow && borrow->load(a, 1, 0).status == PrivateHeapReadGate::Status::Refused,
              "another task's array was accepted by handle alone");
        borrow.reset();
        parked = gate.park(1, *claim);
        check(parked && native.yield_local(1, *claim), "second task did not park safely");
        check(!gate.borrow(1, *claim) && !gate.resume(1, *claim, *parked),
              "stale native claim could access parked roots");
        parked_b.count_down();
    });
    peer.join();

    borrowing_a.wait();
    epoch = gate.request();
    check(epoch.has_value(), "could not request collection");
    auto trace = [&](Heap& actual, std::span<const ManagedRoot> owned, std::span<const ManagedRoot> other) {
        check(borrow_released.load(std::memory_order_acquire), "collector ran during an active raw borrow");
        check(owned.size() == 2 && other.size() == 1, "collector lost a live or parked root");
        for (const auto& root : owned) actual.mark(actual.find(root.handle));
        for (const auto& root : other) actual.mark(actual.find(root.handle));
        actual.sweep([](auto, auto) {});
    };
    std::latch collection_called(1);
    std::jthread collector([&] {
        collection_called.count_down();
        check(gate.collect(*epoch, [&] { return std::span<const ManagedRoot>(globals); }, trace) ==
              PrivateHeapReadGate::Collect::Completed, "stopped-world root collection did not commit");
        collected.count_down();
    });
    collection_called.wait();
    release_a.count_down();
    migrated_b.wait();
    reader.join();
    collector.join();
    check(heap.find(a) && heap.find(b) && heap.find(g) && !heap.find(unreachable),
          "live/parked/authority root ownership did not match real sweep");
    check(gate.collect(*epoch, [&] { return std::span<const ManagedRoot>(globals); }, trace) ==
          PrivateHeapReadGate::Collect::NoLease, "an expired collector epoch was reusable");

    const auto cancelled = gate.request();
    check(cancelled && gate.cancel(*cancelled), "could not cancel non-acquired collection");
    check(gate.collect(*cancelled, [&] { return std::span<const ManagedRoot>(globals); }, trace) ==
          PrivateHeapReadGate::Collect::NoLease, "cancelled collector epoch was reusable");
    gate.stop();
    check(!gate.request(), "stopped gate reopened collection admission");
    native.stop();
    ParallelWorkers invalid_native(1, 1, ParallelWorkers::Ownership::StrictClaims);
    PrivateHeapReadGate invalid_gate(heap, invalid_native, image, 1, 1);
    check(invalid_native.submit(0).has_value(), "invalid-packet fixture could not enroll");
    std::latch invalid_admitted(1), invalid_poll(1);
    std::jthread invalid_worker([&] {
        const auto claim = invalid_native.take_claim(0);
        const std::array<ManagedRoot, PrivateHeapReadGate::root_capacity + 1> oversized{};
        const std::array<ManagedRoot, 1> stale{{{a, 0, EntryKind::Array}}};
        check(claim && !invalid_gate.begin(0, *claim, oversized), "oversized packet was admitted");
        check(invalid_gate.begin(0, *claim, stale), "could not exercise stale typed checkpoint");
        invalid_admitted.count_down();
        invalid_poll.wait();
        check(invalid_gate.poll(0, *claim) && invalid_gate.finish(0, *claim) &&
              invalid_native.complete_claim(0, *claim), "failed collection stranded a live claimant");
    });
    invalid_admitted.wait();
    const auto invalid_epoch = invalid_gate.request();
    check(invalid_epoch.has_value(), "invalid-packet fixture could not request collection");
    invalid_poll.count_down();
    auto never_sweep = [](Heap&, auto, auto) { check(false, "incomplete collector packet called the tracer"); };
    check(invalid_gate.collect(*invalid_epoch, [&] { return std::span<const ManagedRoot>(globals); }, never_sweep) ==
          PrivateHeapReadGate::Collect::InvalidRoot, "collector accepted wrong physical root identity");
    invalid_worker.join();
    invalid_gate.stop();
    invalid_native.stop();
    std::cout << "live_reads=2 parked_migrations=1 stale_task_refusals=2 real_heap_sweep=passed\n";
}
