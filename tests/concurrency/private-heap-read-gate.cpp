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

void verify_exclusive_wide_store() {
    nvr::Image image;
    image.types = {{nvr::TypeKind::Unsigned, 64, 0}, {nvr::TypeKind::Array, 0, 0}};
    Heap heap;
    const std::array<std::uint64_t, 3> data{12, 0xaa7700ffee000001ULL, 91};
    const auto make = [&](ElementWidth width, bool region) {
        const auto id = heap.create_collection(EntryKind::Array, 1, width, data);
        if (region) heap.set_region(heap.find(id));
        return id;
    };
    const auto dest = make(ElementWidth::W8, true), neighbor = make(ElementWidth::W8, true);
    const auto outside = make(ElementWidth::W8, false), wrong_width = make(ElementWidth::W4, true);
    using Gate = PrivateHeapReadGate;
    using Store = Gate::Store;
    const auto try_store = [&](std::uint64_t object, std::uint64_t request_receiver, std::uint64_t slot,
                               std::uint64_t word, bool reacquire, bool omit_root, bool wrong_value) {
        ParallelWorkers native(1, 1, ParallelWorkers::Ownership::StrictClaims);
        const auto ticket = native.submit(19);
        check(ticket.has_value(), "could not mint strict wide-store ticket");
        const ManagedRoot root{object, 1, EntryKind::Array};
        const std::array packet{omit_root ? ManagedRoot{neighbor, 1, EntryKind::Array} : root};
        Gate gate(heap, native, image, 1, 1, Gate::ReaderMode::Exclusive,
                  Gate::WideStorePermit{*ticket, root, slot, word});
        check(!gate.request(), "a write-enabled gate admitted a collector");
        auto owner = native.take_claim(0);
        check(owner && owner->initial_tenure(), "first wide-store owner was not minted");
        if (reacquire) {
            const auto stale = *owner;
            check(native.yield_local(0, stale), "could not yield the old native write owner");
            owner = native.take_claim(0);
            check(owner && owner->immediately_after(stale) && !gate.begin(0, stale, packet) &&
                  !gate.begin(0, *owner, packet) && native.complete_claim(0, *owner),
                  "a yielded/reacquired or stale write capability entered the Heap");
            return Store::Refused;
        }
        check(gate.begin(0, *owner, packet), "valid first wide-store owner failed admission");
        check(!gate.park(0, *owner), "writable registration escaped into a parked continuation");
        auto writable = gate.borrow(0, *owner);
        check(writable.has_value(), "writable exact root did not get a borrow");
        const auto result = writable->store_wide(request_receiver, 1, slot, wrong_value ? word - 1 : word);
        check(writable->store_wide(object, 1, slot, word) == Store::Refused, "a borrower wrote twice");
        writable.reset();
        auto repeated = gate.borrow(0, *owner);
        check(repeated && repeated->store_wide(object, 1, slot, word) == Store::Refused,
              "a new borrow replayed a consumed capability");
        repeated.reset();
        check(gate.finish(0, *owner) && native.complete_claim(0, *owner), "wide-store gate did not release custody");
        return result;
    };
    check(try_store(dest, dest, 0, 44, true, false, false) == Store::Refused &&
          try_store(dest, neighbor, 0, 44, false, false, false) == Store::Refused &&
          try_store(dest, dest, 0, 44, false, false, true) == Store::Refused &&
          try_store(dest, dest, 0, 44, false, true, false) == Store::Refused &&
          try_store(outside, outside, 0, 44, false, false, false) == Store::Refused &&
          try_store(wrong_width, wrong_width, 0, 44, false, false, false) == Store::Refused &&
          try_store(dest, dest, 99, 44, false, false, false) == Store::Bounds,
          "unauthorized wide store reached storage or lost checked bounds");
    check(try_store(dest, dest, 1, 0, false, false, false) == Store::Written &&
          heap.element(heap.find(dest), 0) == data[0] && heap.element(heap.find(dest), 1) == 0 &&
          heap.element(heap.find(dest), 2) == data[2] && heap.element(heap.find(neighbor), 0) == data[0] &&
          heap.element(heap.find(outside), 0) == data[0] && heap.element(heap.find(wrong_width), 0) == data[0],
          "private wide store changed another real cell or failed to preserve zero");
    std::cout << "exclusive_live_wide_store=1 stale_or_wrong_authorizations_refused=6\n";
}

void verify_shared_readers() {
    nvr::Image image;
    image.types = {{nvr::TypeKind::Signed, 64, 0}, {nvr::TypeKind::Array, 0, 0}};
    Heap heap;
    const std::array<std::uint64_t, 2> data{51, 0x8877665544332211ULL};
    const auto make = [&] { return heap.create_collection(EntryKind::Array, 1, ElementWidth::W8, data); };
    const std::array handles{make(), make()};
    const auto garbage = make();
    ParallelWorkers native(2, 2, ParallelWorkers::Ownership::StrictClaims);
    PrivateHeapReadGate gate(heap, native, image, 2, 2, PrivateHeapReadGate::ReaderMode::Shared);

    std::latch first_claimed(1), both_borrowed(2), both_loaded(2), release_first(1), release_second(1),
        first_dropped(1), collection_entered(1);
    std::atomic<unsigned> dropped = 0;
    std::atomic<bool> swept = false;
    std::array<std::optional<PrivateHeapReadGate::Claim>, 2> previous;
    const auto read = [&](std::size_t worker) {
        const auto claim = native.take_claim(worker);
        const std::array<ManagedRoot, 1> packet{{{handles[worker], 1, EntryKind::Array}}};
        check(claim && claim->task().payload == worker && gate.begin(worker, *claim, packet),
              "shared live reader failed strict claim");
        previous[worker] = claim;
        if (worker == 0) first_claimed.count_down();
        {
            auto borrow = gate.borrow(worker, *claim);
            check(borrow.has_value(), "shared live reader failed borrow admission");
            both_borrowed.count_down();
            // Both shared locks must coexist before either reader proceeds.
            both_borrowed.wait();
            const auto word = borrow->load(handles[worker], 1, worker);
            check(word.status == PrivateHeapReadGate::Status::Read && word.bits == data[worker],
                  "shared live read altered canonical slot bits");
            both_loaded.count_down();
            (worker == 0 ? release_first : release_second).wait();
        }
        dropped.fetch_or(1U << worker, std::memory_order_release);
        if (worker == 0) first_dropped.count_down();
        check(!gate.borrow(worker, *claim), "requested collection admitted a new shared borrow");
        check(gate.poll(worker, *claim) && gate.finish(worker, *claim) && native.complete_claim(worker, *claim),
              "shared reader could not acknowledge and release live roots");
    };
    check(native.submit(0).has_value(), "could not dispatch first shared reader");
    std::jthread first(read, 0);
    first_claimed.wait();
    check(native.submit(1).has_value(), "could not dispatch second shared reader");
    std::jthread second(read, 1);
    both_loaded.wait();

    const auto epoch = gate.request();
    check(epoch.has_value(), "could not close shared read admission");
    std::jthread collector([&] {
        collection_entered.count_down();
        const auto result = gate.collect(*epoch, [] { return std::span<const ManagedRoot>{}; },
            [&](Heap& h, std::span<const ManagedRoot> active, auto other) {
                check(dropped.load(std::memory_order_acquire) == 3, "collector entered before both readers drained");
                check(active.size() == 2 && other.empty(), "world stop missed one shared reader's exact roots");
                for (const auto& root : active) h.mark(h.find(root.handle));
                h.sweep([](auto, auto) {});
                swept.store(true, std::memory_order_release);
            });
        check(result == PrivateHeapReadGate::Collect::Completed, "collection did not run after shared reader drain");
    });
    collection_entered.wait();
    release_first.count_down();
    first_dropped.wait();
    check(!swept.load(std::memory_order_acquire), "one released reader did not protect the other borrow");
    release_second.count_down();
    first.join();
    second.join();
    collector.join();
    check(swept && heap.find(handles[0]) && heap.find(handles[1]) && !heap.find(garbage),
          "shared gate changed physical reachability");

    std::latch live_during_stop(1), stopped(1);
    check(native.submit(0).has_value(), "could not reissue a shared reader");
    std::jthread terminal([&] {
        const auto claim = native.take_claim(0);
        const std::array<ManagedRoot, 1> packet{{{handles[0], 1, EntryKind::Array}}};
        check(claim && previous[0] && !gate.begin(0, *previous[0], packet) && gate.begin(0, *claim, packet),
              "stale claim accessed newly issued shared-reader custody");
        auto borrow = gate.borrow(0, *claim);
        check(borrow && borrow->load(handles[0], 1, 0).status == PrivateHeapReadGate::Status::Read,
              "stop fixture never entered a shared borrow");
        live_during_stop.count_down();
        stopped.wait();
        borrow.reset();
        check(!gate.poll(0, *claim) && !gate.borrow(0, *claim) && native.complete_claim(0, *claim),
              "stop failed to revoke a drained shared-reader registration");
    });
    live_during_stop.wait();
    gate.stop();
    stopped.count_down();
    terminal.join();
    native.stop();
    check(!gate.request(), "stopped shared-reader gate accepted another request");
    std::cout << "overlapping_live_readers=2 ordered_reader_drain=passed shared_stop=passed\n";
}
}

int main() {
    verify_exclusive_wide_store();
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
    verify_shared_readers();
}
