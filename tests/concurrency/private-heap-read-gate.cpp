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

void verify_scoped_sealed_store_decision() {
    using Gate = PrivateHeapReadGate;
    enum class Test { Commit, Refuse, Drop, WithdrawFirst, StopFirst, StopSealed };
    for (const auto test : {Test::Commit, Test::Refuse, Test::Drop, Test::WithdrawFirst, Test::StopFirst, Test::StopSealed}) {
        nvr::Image image;
        image.types = {{nvr::TypeKind::Unsigned, 64, 0}, {nvr::TypeKind::Array, 0, 0}};
        Heap heap;
        const std::array<std::uint64_t, 3> old{37, 71, 83};
        std::array<ManagedRoot, 2> roots;
        ParallelWorkers native(2, 2, ParallelWorkers::Ownership::StrictClaims);
        std::array<Gate::WideStorePermit, 2> permits;
        for (std::size_t i = 0; i < roots.size(); ++i) {
            const auto handle = heap.create_collection(EntryKind::Array, 1, ElementWidth::W8, old);
            heap.set_region(heap.find(handle));
            roots[i] = {handle, 1, EntryKind::Array};
            const auto task = native.submit(i + 41);
            check(task.has_value(), "sealed fixture missed native ticket");
            permits[i] = {*task, roots[i], 1, 119 + i};
        }
        Gate gate(heap, native, image, permits);
        std::latch first(1), armed(2), try_while_ineligible(1), tried(2), settle(1);
        std::atomic<unsigned> published = 0;
        const bool will_store = test == Test::Commit || test == Test::StopSealed;
        const bool will_seal = test != Test::WithdrawFirst && test != Test::StopFirst;
        const auto worker = [&](unsigned index) {
            const auto claim = native.take_claim(index);
            check(claim && claim->task() == permits[index].ticket &&
                  gate.begin(index, *claim, std::span(roots).subspan(index, 1)), "actual sealed owner claim");
            if (!index) first.count_down();
            {
                auto loan = gate.borrow(index, *claim);
                check(loan && loan->prepare_wide_store(roots[index].handle, 1, 1, permits[index].bits) ==
                           Gate::Store::Prepared, "actual sealed owner must arm before decision");
                armed.count_down();
                try_while_ineligible.wait();
                check(loan->commit_wide_store() == Gate::Store::Refused, "armed or sealed alone made a physical store");
                if (test == Test::WithdrawFirst && !index)
                    check(loan->withdraw_prepared_store(), "early cooperative loss must close the decision");
                if (will_seal)
                    check(!loan->withdraw_prepared_store() && !gate.seal_prepared_pair(),
                          "sealed worker can neither withdraw nor publish");
                tried.count_down();
                settle.wait();
                if (will_store) {
                    check(published.load(std::memory_order_acquire) == 1,
                          "writer became eligible before the publication callback");
                    check(loan->commit_wide_store() == Gate::Store::Written, "published sealed store never happened");
                }
                check(loan->commit_wide_store() == Gate::Store::Refused, "store repeated or survived refusal");
            }
            check(gate.finish(index, *claim) && native.complete_claim(index, *claim), "release exact owner once");
        };
        std::jthread a(worker, 0);
        first.wait();
        std::jthread b_thread(worker, 1);
        armed.wait();
        if (test == Test::StopFirst) gate.stop();
        if (will_seal) {
            auto token = gate.seal_prepared_pair();
            check(token && !gate.abort_prepared_pair() && !gate.grant_prepared_pair(), "seal unique before any store");
            auto moved = std::move(*token);
            unsigned accidental_calls = 0;
            const auto stale = [&]() noexcept { ++accidental_calls; return true; };
            check(!token->publish(stale), "moved-from token authorized publication");
            std::jthread foreign([&] {
                check(!moved.publish(stale), "foreign native thread decided sealed token");
            });
            foreign.join();
            if (test == Test::StopSealed) {
                std::jthread stop([&] { gate.stop(); });
                stop.join(); // stop is real and concurrent with custody, not a fake decision bit
            }
            try_while_ineligible.count_down();
            tried.wait();
            if (test != Test::Drop) {
                check(moved.publish([&]() noexcept {
                    check(!moved.publish(stale) && !gate.seal_prepared_pair(),
                          "publisher can reenter the same token or mint another one");
                    if (will_store) published.fetch_add(1, std::memory_order_release);
                    return will_store; // publication rollback on false
                }) == will_store, "exact publisher return chooses the whole decision");
                check(!moved.publish(stale), "spent token survived publication");
            }
            check(!accidental_calls, "stale, foreign or reentrant token ran publisher");
        } else {
            try_while_ineligible.count_down();
            tried.wait();
            check(!gate.seal_prepared_pair(), "already stopped or withdrawn cohort minted a seal");
        }
        settle.count_down();
        a.join();
        b_thread.join();
        for (unsigned i = 0; i < roots.size(); ++i) {
            const auto ref = heap.find(roots[i].handle);
            check(heap.element(ref, 0) == old[0] && heap.element(ref, 2) == old[2] &&
                  heap.element(ref, 1) == (will_store ? permits[i].bits : old[1]),
                  "sealed decision wrote a neighbor or made a subset effect");
        }
        check(!gate.seal_prepared_pair(), "retired native arm revived after final settlement");
    }
    std::cout << "sealed_store_token_commit_refuse_drop_withdraw_stop=6 passed\n";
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

void verify_store_cohort_peer_root_exclusion() {
    using Gate = PrivateHeapReadGate;
    nvr::Image image;
    image.types = {{nvr::TypeKind::Unsigned, 64, 0}};
    image.layouts.resize(1);
    image.layouts.front().fields = {0};
    Heap heap;
    std::array<ManagedRoot, Gate::maximum_store_width> roots;
    for (auto& root : roots) root = {heap.create_object(0, 1), 0, EntryKind::Object};
    unsigned refused = 0;
    for (const std::size_t width : {3, 4}) {
        ParallelWorkers native(width, width, ParallelWorkers::Ownership::StrictClaims);
        std::array<Gate::WideStorePermit, Gate::maximum_store_width> permits;
        for (std::size_t i = 0; i < width; ++i)
            permits[i] = {native.submit(i + 1).value(), roots[i], 0, i + 11};
        Gate gate(heap, native, image, std::span(permits).first(width));
        for (std::size_t i = 0; i < width; ++i) {
            const auto claim = native.take_claim(i);
            check(claim && claim->task() == permits[i].ticket, "cohort root test took wrong task");
            for (std::size_t j = 0; j < width; ++j) {
                if (i == j) continue;
                const std::array leaked{roots[i], roots[j]};
                check(!gate.begin(i, *claim, leaked), "cohort admitted its own root with a peer backing");
                ++refused;
            }
            check(gate.begin(i, *claim, std::span(roots).subspan(i, 1)) &&
                  gate.finish(i, *claim) && native.complete_claim(i, *claim),
                  "peer root rejection spent the unmodified owner's exact claim");
        }
        check(!gate.grant_prepared_pair(), "root-only claim accidentally armed a cohort store");
        native.stop();
    }
    check(refused == 18, "wide cohort did not test all ordered peer root pairs");
    std::cout << "cohort_peer_root_refusals=" << refused << " width=3,4 exact_own_roots=accepted\n";
}

void verify_ordinary_object_field_bits() {
    using Gate = PrivateHeapReadGate;
    using Store = Gate::Store;
    nvr::Image image;
    image.types = {{nvr::TypeKind::Unsigned, 64, 0}, {nvr::TypeKind::Object, 0, 0}};
    image.layouts = {{nvr::absent, {0, 0}, {}}, {nvr::absent, {0, 1}, {}}};
    Heap heap;
    const std::array handles{heap.create_object(0, 2), heap.create_object(0, 2)};
    for (const auto handle : handles) heap.set_field(heap.find(handle), 1, 491);
    const auto mixed = heap.create_object(1, 2);
    ParallelWorkers native(2, 2, ParallelWorkers::Ownership::StrictClaims);
    const auto first = native.submit(91), second = native.submit(92);
    check(first && second, "cannot issue scalar object owners");
    const std::array<Gate::WideStorePermit, 2> proof{{
        {*first, {handles[0], 0, EntryKind::Object}, 0, 0},
        {*second, {handles[1], 0, EntryKind::Object}, 0, 0xffff000000000010ULL},
    }};
    auto same = proof, managed = proof;
    same[1].receiver = same[0].receiver;
    same[1].index = 1; // Different cell, same backing and same init-bit word.
    managed[1].receiver = {mixed, 1, EntryKind::Object};
    unsigned rejected = 0;
    for (const auto& bad : {same, managed}) {
        try { Gate failed(heap, native, image, bad); }
        catch (const std::invalid_argument&) { ++rejected; }
    }
    check(rejected == 2, "same physical object or non-scalar layout could be borrowed for mutation");
    Gate gate(heap, native, image, proof);
    check(!gate.request(), "ordinary scalar object grants cannot be combined with a collector");
    std::latch first_acquired(1), armed(2), grant(1), written(2);
    const auto worker = [&](std::size_t index) {
        const auto claim = native.try_take_exact_injection_claim(index, proof[index].ticket);
        check(claim && gate.begin(index, *claim, std::span(&proof[index].receiver, 1)), "misbound field owner");
        if (!index) first_acquired.count_down();
        auto borrow = gate.borrow(index, *claim);
        check(borrow && borrow->prepare_scalar_field_store(handles[index], 0, 0, proof[index].bits) == Store::Prepared &&
              borrow->commit_wide_store() == Store::Refused, "unissued object field grant wrote or failed to arm");
        armed.count_down();
        grant.wait();
        check(borrow->commit_wide_store() == Store::Written && borrow->commit_wide_store() == Store::Refused,
              "object field failed to store exactly once");
        written.count_down();
        written.wait();
        borrow.reset();
        check(gate.finish(index, *claim) && native.complete_claim(index, *claim), "object owner was lost on return");
    };
    std::jthread left(worker, 0);
    first_acquired.wait();
    std::jthread right(worker, 1);
    armed.wait();
    for (const auto handle : handles)
        check(!heap.initialized(heap.find(handle), 0), "field was initialized before the irrevocable grant");
    check(gate.grant_prepared_pair(), "ready writers did not get their single grant");
    grant.count_down();
    left.join();
    right.join();
    for (std::size_t i = 0; i < handles.size(); ++i) {
        const auto ref = heap.find(handles[i]);
        check(heap.initialized(ref, 0) && heap.field(ref, 0) == proof[i].bits &&
              heap.initialized(ref, 1) && heap.field(ref, 1) == 491, "word or neighboring init bits changed incorrectly");
    }
    std::cout << "paired_scalar_object_init=2 same_backing_distinct_fields_refused=1" << std::endl;
}

void verify_ordered_object_field_lists() {
    using Gate = PrivateHeapReadGate;
    using Store = Gate::Store;
    nvr::Image image;
    image.types = {{nvr::TypeKind::Unsigned, 64, 0}};
    image.layouts = {{nvr::absent, {0, 0, 0}, {}}};
    for (const bool mismatch : {false, true}) {
        Heap heap;
        const std::array handles{heap.create_object(0, 3), heap.create_object(0, 3)};
        for (const auto handle : handles) heap.set_field(heap.find(handle), 1, 491);
        ParallelWorkers native(2, 2, ParallelWorkers::Ownership::StrictClaims);
        const auto first = native.submit(91).value(), second = native.submit(92).value();
        const std::array<Gate::WideStorePermit, 2> proof{{
            {first, {handles[0], 0, EntryKind::Object}, 0, 0, {}, Gate::FieldWord{2, 997}},
            {second, {handles[1], 0, EntryKind::Object}, 2, 956, {}, Gate::FieldWord{0, 0xffff000000000010ULL}},
        }};
        auto repeat = proof, outside = proof;
        repeat[1].second_field->index = 2;
        outside[1].second_field->index = 3;
        for (const auto& invalid : {repeat, outside}) {
            bool refused = false;
            try { Gate invalid_gate(heap, native, image, invalid); }
            catch (const std::invalid_argument&) { refused = true; }
            check(refused, "invalid second field offset was accepted at construction");
        }
        Gate gate(heap, native, image, proof);
        check(!gate.request(), "an armed field-list cohort must not enable collection");
        std::latch first_claimed(1), prepared(2), decided(1), returned(2);
        const auto worker = [&](std::size_t index) {
            const auto claim = native.try_take_exact_injection_claim(index, proof[index].ticket);
            check(claim && gate.begin(index, *claim, std::span(&proof[index].receiver, 1)), "misbound field-list owner");
            if (index == 0) first_claimed.count_down();
            auto borrow = gate.borrow(index, *claim);
            auto offered = proof[index].second_field;
            if (mismatch && index == 1) ++offered->bits;
            const auto& permit = proof[index];
            check(borrow && borrow->prepare_scalar_fields(handles[index], 0,
                        {static_cast<std::uint32_t>(permit.index), permit.bits}, offered) ==
                      (mismatch && index == 1 ? Store::Refused : Store::Prepared) &&
                  borrow->commit_wide_store() == Store::Refused, "unissued or malformed second field became writable");
            prepared.count_down();
            decided.wait();
            check(borrow->commit_wide_store() == (mismatch ? Store::Refused : Store::Written) &&
                  borrow->commit_wide_store() == Store::Refused, "field list did not settle exactly once");
            returned.count_down();
            returned.wait();
            borrow.reset();
            check(gate.finish(index, *claim) && native.complete_claim(index, *claim), "field-list owner was leaked");
        };
        std::jthread left(worker, 0);
        first_claimed.wait();
        std::jthread right(worker, 1);
        prepared.wait();
        for (auto handle : handles) {
            const auto ref = heap.find(handle);
            check(!heap.initialized(ref, 0) && !heap.initialized(ref, 2) && heap.field(ref, 1) == 491,
                  "some field-list word changed before grant");
        }
        check(gate.grant_prepared_pair() == !mismatch, "a partial exact backing loan granted");
        if (mismatch) check(gate.abort_prepared_pair(), "could not irrevocably abort malformed second word");
        decided.count_down();
        left.join();
        right.join();
        for (unsigned i = 0; i < handles.size(); ++i) {
            const auto ref = heap.find(handles[i]);
            const auto& permit = proof[i];
            for (const auto word : {Gate::FieldWord{static_cast<std::uint32_t>(permit.index), permit.bits},
                                    *permit.second_field})
                check(heap.initialized(ref, word.index) == !mismatch &&
                      (mismatch || heap.field(ref, word.index) == word.bits), "bad field-list bits or initialization");
            check(heap.initialized(ref, 1) && heap.field(ref, 1) == 491, "neighbor sharing init word was corrupted");
        }
    }
    std::cout << "ordered_same_owner_fields=4 mismatched_second_committed_words=0 shared_init_word_preserved=1\n";
}

void verify_disjoint_object_backing_sets() {
    using Gate = PrivateHeapReadGate;
    using Store = Gate::Store;
    nvr::Image image;
    image.types = {{nvr::TypeKind::Unsigned, 64, 0}};
    image.layouts = {{nvr::absent, {0, 0}, {}}};
    Heap heap;
    std::array<ManagedRoot, 4> actual;
    for (auto& root : actual) {
        root = {heap.create_object(0, 2), 0, EntryKind::Object};
        heap.set_field(heap.find(root.handle), 1, 42);
    }
    ParallelWorkers native(2, 2, ParallelWorkers::Ownership::StrictClaims);
    const std::array<Gate::WideStorePermit, 2> proof{{
        {native.submit(7).value(), actual[0], 0, 17, {}, Gate::FieldWord{0, 18}, actual[1]},
        {native.submit(8).value(), actual[2], 0, 90, {}, Gate::FieldWord{0, 91}, actual[3]},
    }};
    const auto rejects = [&](const auto& offered) {
        try { Gate reject(heap, native, image, offered); }
        catch (const std::invalid_argument&) { return true; }
        return false;
    };
    for (const bool first : {false, true}) for (const auto& peer : std::span(actual).first(2)) {
        auto shared = proof;
        if (first) shared[1].receiver = peer;
        else shared[1].second_receiver = peer;
        check(rejects(shared), "physical backing cross-product admitted an overlapping object");
    }
    {
        Gate gate(heap, native, image, proof);
        std::latch acquired(1), armed(2), decided(1), finished(2);
        const auto worker = [&](std::size_t i) {
            const auto& permit = proof[i];
            const auto my = native.try_take_exact_injection_claim(i, permit.ticket);
            check(my.has_value(), "missing exact backing grant claim");
            if (i == 0) acquired.count_down();
            const std::array packet{actual[i * 2], actual[i * 2 + 1]};
            const std::array leaked{packet[0], packet[1], actual[(1 - i) * 2 + 1]};
            check(!gate.begin(i, *my, std::span(packet).first(1)) && !gate.begin(i, *my, leaked) &&
                  gate.begin(i, *my, packet), "missing own second root or foreign second root was admitted");
            auto borrow = gate.borrow(i, *my);
            check(borrow && borrow->prepare_scalar_fields(packet[0].handle, 0,
                      {0, permit.bits}, permit.second_field, packet[1]) == Store::Prepared &&
                  borrow->commit_wide_store() == Store::Refused, "two backings failed to arm without writing");
            armed.count_down();
            decided.wait();
            check(borrow->commit_wide_store() == Store::Written &&
                  borrow->commit_wide_store() == Store::Refused, "two backings failed exact one-shot commit");
            finished.count_down();
            finished.wait();
            borrow.reset();
            check(gate.finish(i, *my) && native.complete_claim(i, *my), "two-target worker custody not returned");
        };
        std::jthread left(worker, 0);
        acquired.wait();
        std::jthread right(worker, 1);
        armed.wait();
        for (const auto root : actual)
            check(!heap.initialized(heap.find(root.handle), 0), "two-target grant wrote before entire wave was ready");
        check(!gate.request() && gate.grant_prepared_pair(), "two-target grants conflicted with collection or refused");
        decided.count_down();
        left.join();
        right.join();
        for (std::size_t i = 0; i < actual.size(); ++i) {
            const auto ref = heap.find(actual[i].handle);
            const auto expected = (i % 2 == 0) ? proof[i / 2].bits : proof[i / 2].second_field->bits;
            check(heap.initialized(ref, 0) && heap.field(ref, 0) == expected && heap.field(ref, 1) == 42,
                  "one exact backing or its neighbor was corrupted");
        }
    }
    // The language's task-transfer API cannot legally inject this unsafe
    // packet. Exercise the real heap's retained-target naming here.
    const auto original = actual[1].handle;
    const auto alias = heap.retain_storage(original, heap.find(original));
    check(alias != original && heap.find(alias) == heap.find(original),
          "actual retained logical handle did not share physical backing");
    auto renamed = proof;
    renamed[1].second_receiver = ManagedRoot{alias, 0, EntryKind::Object};
    check(rejects(renamed) && !heap.has_published_storage(heap.find(actual[3].handle)),
          "a retained alias admitted a forged peer ownership set");
    native.stop();
    std::cout << "disjoint_two_object_writers=2 cross_product_refusals=4 retained_physical_alias_refusals=1\n";
}

void verify_disjoint_live_writes() {
    using Gate = PrivateHeapReadGate;
    nvr::Image image;
    image.types = {{nvr::TypeKind::Unsigned, 64, 0}, {nvr::TypeKind::Array, 0, 0}};
    Heap heap;
    const std::array<std::uint64_t, 3> contents{101, 0x11223344556677ffULL, 303};
    const auto make = [&](bool region) {
        const auto id = heap.create_collection(EntryKind::Array, 1, ElementWidth::W8, contents);
        if (region) heap.set_region(heap.find(id));
        return id;
    };
    const std::array ids{make(true), make(true)};
    const auto garbage = make(false);
    const std::array<ManagedRoot, 2> roots{{{ids[0], 1, EntryKind::Array}, {ids[1], 1, EntryKind::Array}}};
    const std::array<std::uint64_t, 2> written{0, 0xffff000000000011ULL};
    ParallelWorkers native(2, 2, ParallelWorkers::Ownership::StrictClaims);
    const auto a = native.submit(91), b = native.submit(92);
    check(a && b, "cannot reserve independent native writer tickets");
    const std::array<Gate::WideStorePermit, 2> permits{{{*a, roots[0], 1, written[0]},
                                                       {*b, roots[1], 1, written[1]}}};
    auto overlapping = permits;
    overlapping[1].receiver = overlapping[0].receiver;
    auto duplicate = permits;
    duplicate[1].ticket = duplicate[0].ticket;
    auto out_of_region = permits;
    out_of_region[1].receiver.handle = garbage;
    unsigned rejected = 0;
    for (const auto& impossible : {overlapping, duplicate, out_of_region}) {
        try { Gate bad(heap, native, image, impossible); }
        catch (const std::invalid_argument&) { ++rejected; }
    }
    check(rejected == 3, "disjoint proof admitted an overlapping, duplicate or unmanaged permit");
    Gate gate(heap, native, image, permits);
    std::latch first_claimed(1), both_borrowed(2), prepare(1), both_armed(2), denied_workers(2), write(1),
        both_written(2), release_first(1), release_second(1), first_dropped(1), collect_requested(1);
    std::atomic<unsigned> dropped = 0;
    std::atomic<bool> swept = false;
    const auto mutate = [&](std::size_t worker) {
        const auto claim = native.take_claim(worker);
        const std::array packet{roots[worker]};
        check(claim && claim->task() == permits[worker].ticket, "wrong independent writer tenure");
        check(!gate.begin(worker, *claim, roots), "a writer registered its peer's private array");
        check(gate.begin(worker, *claim, packet), "failed to bind the private array to its actual first owner");
        if (worker == 0) first_claimed.count_down();
        check(!gate.park(worker, *claim), "a writable buffer became migratable");
        {
            auto borrow = gate.borrow(worker, *claim);
            check(borrow.has_value(), "disjoint writer could not acquire its mutable buffer");
            both_borrowed.count_down();
            prepare.wait();
            check(borrow->store_wide(ids[worker], 1, 1, written[worker]) == Gate::Store::Refused,
                  "dual mutation used single-store shortcut");
            check(borrow->prepare_wide_store(ids[worker], 1, 1, written[worker]) == Gate::Store::Prepared &&
                  borrow->commit_wide_store() == Gate::Store::Refused,
                  "independent writer mutated before pair grant");
            both_armed.count_down();
            both_armed.wait();
            check(!gate.grant_prepared_pair() && !gate.abort_prepared_pair(), "native worker decided its own grant");
            denied_workers.count_down();
            write.wait();
            check(borrow->commit_wide_store() == Gate::Store::Written,
                  "independent prevalidated writer did not mutate its real backing word");
            check(borrow->commit_wide_store() == Gate::Store::Refused,
                  "independent writer escaped its one-shot permit");
            both_written.count_down();
            (worker == 0 ? release_first : release_second).wait();
        }
        dropped.fetch_or(1U << worker, std::memory_order_release);
        if (worker == 0) first_dropped.count_down();
        check(!gate.borrow(worker, *claim), "requested collection rearmed a disjoint writer");
        check(gate.poll(worker, *claim), "disjoint writer failed to publish its collector root");
        check(!gate.borrow(worker, *claim), "collection completion rearmed a disjoint writer");
        check(gate.finish(worker, *claim) && native.complete_claim(worker, *claim),
              "disjoint writer did not return native custody");
    };
    std::jthread first(mutate, 0);
    first_claimed.wait();
    std::jthread second(mutate, 1);
    both_borrowed.wait(); // Both independently owned mutable leases coexist.
    check(!gate.grant_prepared_pair(), "authority committed before both workers prevalidated their stores");
    const auto epoch = gate.request();
    check(epoch.has_value(), "could not request a collector fence for both writers");
    std::jthread collector([&] {
        collect_requested.count_down();
        const auto result = gate.collect(*epoch, [] { return std::span<const ManagedRoot>{}; },
            [&](Heap& managed, auto active, auto other) {
                check(dropped.load(std::memory_order_acquire) == 3,
                      "collector entered while a real disjoint store still owned backing bytes");
                check(active.size() == 2 && other.empty(), "collector missed a disjoint writer's root");
                for (const auto& expected : roots) {
                    check(std::ranges::any_of(active, [&](const auto& root) {
                        return root.handle == expected.handle && root.heap_type == expected.heap_type &&
                               root.kind == expected.kind && root.matches_live(managed);
                    }), "collector saw a duplicate or wrong physical writer root");
                }
                for (const auto& root : active) managed.mark(managed.find(root.handle));
                managed.sweep([](auto, auto) {});
                swept.store(true, std::memory_order_release);
            });
        check(result == Gate::Collect::Completed, "collector did not sweep after both actual writers drained");
    });
    collect_requested.wait();
    prepare.count_down();
    denied_workers.wait();
    check(gate.grant_prepared_pair() && !gate.grant_prepared_pair() && !gate.abort_prepared_pair(),
          "both-pair grant was not exact and irrevocable");
    write.count_down();
    both_written.wait(); // Neither actual store was delayed until its peer dropped.
    release_first.count_down();
    first_dropped.wait();
    check(!swept.load(std::memory_order_acquire), "one writer drain falsely admitted collection");
    release_second.count_down();
    first.join();
    second.join();
    collector.join();
    check(swept && !heap.find(garbage), "collector fence did not reclaim only the unrelated garbage");
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const auto ref = heap.find(ids[i]);
        check(ref && heap.element(ref, 0) == contents[0] && heap.element(ref, 1) == written[i] &&
              heap.element(ref, 2) == contents[2] && heap.elements(ref).width == ElementWidth::W8,
              "post-sweep wide writer changed neighboring data, identity or element width");
    }
    ParallelWorkers spoof(2, 2, ParallelWorkers::Ownership::StrictClaims);
    const auto left = spoof.submit(1), right = spoof.submit(2);
    check(left && right, "cannot reserve fresh spoof-check permits");
    const std::array<Gate::WideStorePermit, 2> adversarial{{{*left, roots[0], 1, 77},
                                                           {*right, roots[1], 1, 77}}};
    Gate protected_pair(heap, spoof, image, adversarial);
    const auto claimant = spoof.take_claim(0);
    check(claimant && protected_pair.begin(0, *claimant, std::span(roots).first(1)),
          "cannot bind the legitimate claimant for cross-store check");
    {
        auto borrow = protected_pair.borrow(0, *claimant);
        check(borrow && borrow->prepare_wide_store(ids[1], 1, 1, 77) == Gate::Store::Refused &&
              borrow->commit_wide_store() == Gate::Store::Refused,
              "a fresh native claimant wrote to its peer before using its own permit");
    }
    check(protected_pair.finish(0, *claimant) && spoof.complete_claim(0, *claimant) &&
          heap.element(heap.find(ids[1]), 1) == written[1], "wrong claimant changed its peer's backing");
    spoof.stop();

    // Both workers really arm a different, irreversible update. Abort
    // after both validations, before authorization, and prove both
    // existing arrays remain byte-identical at their relevant elements.
    ParallelWorkers aborted_native(2, 2, ParallelWorkers::Ownership::StrictClaims);
    const auto c = aborted_native.submit(17), d = aborted_native.submit(18);
    check(c && d, "cannot issue aborted-pair domain");
    const std::array<Gate::WideStorePermit, 2> aborted_permits{{{*c, roots[0], 1, 13},
                                                               {*d, roots[1], 1, 19}}};
    Gate aborted(heap, aborted_native, image, aborted_permits);
    std::latch first_aborted_ready(1), both_aborted_ready(2), decision_made(1);
    const auto abandoned = [&](std::size_t worker) {
        const auto claim = aborted_native.take_claim(worker);
        const auto& permit = aborted_permits[worker];
        check(claim && claim->task() == permit.ticket && aborted.begin(worker, *claim, std::span(roots).subspan(worker, 1)),
              "cannot bind aborted-pair claimant");
        {
            auto borrow = aborted.borrow(worker, *claim);
            check(borrow && borrow->prepare_wide_store(ids[worker], 1, 1, permit.bits) == Gate::Store::Prepared,
                  "aborted pair never really armed the live write");
            if (worker == 0) first_aborted_ready.count_down();
            both_aborted_ready.count_down();
            decision_made.wait();
            check(borrow->commit_wide_store() == Gate::Store::Refused, "aborted pair still mutated Heap");
        }
        check(aborted.finish(worker, *claim) && aborted_native.complete_claim(worker, *claim),
              "aborted pair did not return both live claims");
    };
    std::jthread cancelled_a(abandoned, 0);
    first_aborted_ready.wait();
    std::jthread cancelled_b(abandoned, 1);
    both_aborted_ready.wait();
    check(aborted.abort_prepared_pair() && !aborted.grant_prepared_pair(), "aborted pair was revivable");
    decision_made.count_down();
    cancelled_a.join();
    cancelled_b.join();
    check(heap.element(heap.find(ids[0]), 1) == written[0] && heap.element(heap.find(ids[1]), 1) == written[1],
          "aborted armed pair changed a real cell");
    // Returning a ready loan before the decision revokes the whole
    // batch, even if the second exact claimant subsequently becomes ready.
    ParallelWorkers lost_native(2, 2, ParallelWorkers::Ownership::StrictClaims);
    const auto e = lost_native.submit(31), f = lost_native.submit(32);
    check(e && f, "cannot issue loss-check pair");
    const std::array<Gate::WideStorePermit, 2> lost_permits{{{*e, roots[0], 1, 38},
                                                            {*f, roots[1], 1, 48}}};
    Gate lost(heap, lost_native, image, lost_permits);
    for (std::size_t i = 0; i < lost_permits.size(); ++i) {
        const auto claim = lost_native.take_claim(i);
        check(claim && lost.begin(i, *claim, std::span(roots).subspan(i, 1)), "cannot bind loss-check claimant");
        {
            auto borrow = lost.borrow(i, *claim);
            check(borrow && borrow->prepare_wide_store(ids[i], 1, 1, lost_permits[i].bits) ==
                       (i == 0 ? Gate::Store::Prepared : Gate::Store::Refused),
                  "lost ready loan did not fence the second claimant");
        }
        check(lost.finish(i, *claim) && lost_native.complete_claim(i, *claim), "loss-check custody did not return");
    }
    check(!lost.grant_prepared_pair() && heap.element(heap.find(ids[0]), 1) == written[0] &&
          heap.element(heap.find(ids[1]), 1) == written[1], "lost ready loan could authorize late stores");
    std::cout << "overlapping_live_writers=2 collector_after_both_drained=passed"
                 " disjoint_admission_refusals=3 peer_store_refused=1 authority_pair_grant=1"
                 " aborted_pair_stores=0 lost_ready_pair_stores=0\n";
}

void verify_sealed_prearm_writer_claims() {
    using Gate = PrivateHeapReadGate;
    nvr::Image image;
    image.types = {{nvr::TypeKind::Unsigned, 64, 0}, {nvr::TypeKind::Array, 0, 0}};
    Heap heap;
    const std::array<std::uint64_t, 3> data{2, 0x8877665544332211ULL, 5};
    const auto create = [&] {
        const auto id = heap.create_collection(EntryKind::Array, 1, ElementWidth::W8, data);
        heap.set_region(heap.find(id));
        return id;
    };
    const std::array handles{create(), create()};
    const std::array<ManagedRoot, 2> roots{{{handles[0], 1, EntryKind::Array}, {handles[1], 1, EntryKind::Array}}};
    ParallelWorkers native(2, 2, ParallelWorkers::Ownership::StrictClaims);
    const auto a = native.submit(73).value(), b = native.submit(101).value();
    const auto first_a = native.take_claim(0).value(), first_b = native.take_claim(1).value();
    check(native.yield_local(0, first_a) && native.yield_local(1, first_b), "could not queue both unarmed writers");
    check(!native.try_steal_claim(0, 0), "peer-only steal consumed its own queue");
    const auto second_b = native.try_steal_claim(0, 1).value(), second_a = native.try_steal_claim(1, 0).value();
    check(second_b.immediately_after(first_b) && second_a.immediately_after(first_a),
          "the two lenders did not acquire each other's exact parked continuations");
    const std::array<Gate::WideStorePermit, 2> sealed{{
        {a, roots[0], 1, 77, Gate::PreArmHandoff{first_a, second_a, 0, 1}},
        {b, roots[1], 1, 88, Gate::PreArmHandoff{first_b, second_b, 1, 0}}}};
    auto unsealed = sealed;
    unsealed[1].handoff.reset();
    auto wrong = sealed;
    wrong[1].handoff = sealed[0].handoff;
    for (const auto& invalid : {unsealed, wrong}) {
        bool refused = false;
        try { Gate malformed(heap, native, image, invalid); }
        catch (const std::invalid_argument&) { refused = true; }
        check(refused, "wrong or partial pre-arm authority seal constructed a gate");
    }
    Gate gate(heap, native, image, sealed);
    check(!gate.request(), "migrated writer admitted a concurrent collector");
    check(!gate.begin(0, first_a, std::span(roots).first(1)) &&
          !gate.begin(1, first_a, std::span(roots).first(1)) &&
          !gate.begin(0, second_b, std::span(roots).first(1)),
          "stale writer or peer-only root managed to enter the sealed gate");
    check(native.yield_local(1, second_a), "could not relinquish the sealed claim before borrowing");
    const auto third_a = native.take_claim(1).value();
    check(third_a.immediately_after(second_a) && !gate.begin(1, second_a, std::span(roots).first(1)) &&
          !gate.begin(1, third_a, std::span(roots).first(1)) && !gate.grant_prepared_pair(),
          "the pre-arm seal admitted a later tenure or revived an old one");
    check(native.complete_claim(1, third_a) && native.complete_claim(0, second_b) &&
          heap.element(heap.find(handles[0]), 1) == data[1] && heap.element(heap.find(handles[1]), 1) == data[1],
          "failed handoff changed old backing words");
    std::cout << "prearm_partial_and_wrong_seals_refused=2 retired_and_third_tenures_refused=1 gc_refused=1\n";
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
    verify_scoped_sealed_store_decision();
    verify_exclusive_wide_store();
    verify_disjoint_live_writes();
    verify_store_cohort_peer_root_exclusion();
    verify_ordinary_object_field_bits();
    verify_ordered_object_field_lists();
    verify_disjoint_object_backing_sets();
    verify_sealed_prearm_writer_claims();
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
