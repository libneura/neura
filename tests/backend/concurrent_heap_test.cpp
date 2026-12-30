// Owner-side invalidation and detached sweep, independent of worker timing.
#include "nvm/heap.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace neura::nvm;

void check(bool result, const char* operation) {
    if (!result) {
        std::fprintf(stderr, "concurrent heap: %s\n", operation);
        std::exit(EXIT_FAILURE);
    }
}

// A sweep counts a page's subtotal anew from its survivors. A list stays out
// of it, as everywhere else: the list can grow afterwards, and a later
// detached sweep must credit the cells it has then.
enum class Marks { Whole, WholeOld, Minor, Moved, Entries };
void charges_after_a_sweep(Marks marks, bool large) {
    Heap heap;
    heap.track_gc_writes();
    for (int i = 0; i < 300; ++i) heap.create_object(1, 1);
    const std::vector<std::uint64_t> cells(100, 7);
    const auto id = heap.create_collection(EntryKind::List, 2, ElementWidth::W8, cells);
    // With an entry that no size class holds, the sweep reads the page.
    if (large) heap.create_object(1, 300);
    const auto dead = heap.create_object(1, 1);
    for (int i = 0; i < 300; ++i) heap.create_object(1, 1);
    const auto last = heap.create_object(1, 1);
    const std::uint64_t frontier = marks == Marks::Minor ? 270 : 0;
    for (std::uint64_t h = frontier + 1; h <= last; ++h) {
        if (h == dead) continue;
        if (marks == Marks::Entries) heap.mark(heap.find(h));
        else heap.mark_in_page(h, heap.find(h));
    }
    std::uint64_t dropped = 0;
    const auto of_page = [&](std::uint64_t count) { dropped += count; };
    const auto of_entry = [&](std::uint64_t, std::uint64_t count) { dropped += count; };
    if (marks == Marks::Moved) heap.page_marks_to_entries();
    if (marks == Marks::Moved) heap.sweep_young(0, of_entry);
    else if (marks == Marks::Entries) heap.sweep_arm_old(of_entry, 0);
    else heap.sweep_marked_pages(frontier, marks == Marks::WholeOld ? last : 0, of_page);
    check(dropped == 2 && !heap.find(dead), "serial sweep");
    check(heap.check().empty(), "page charge after a sweep");
    const auto list = heap.find(id);
    for (int i = 0; i < 1000; ++i) heap.append(list, 7);
    Heap::SweepBatch batch;
    check(heap.sweep_pages(batch) == 601 * 2 + 1 + 1100 + (large ? 301 : 0), "credit for a list that grew after a sweep");
    batch.sweep();
    batch.merge(heap);
    check(heap.check().empty(), "invariants after both sweeps");
}

// The dead blocks of a detached sweep that end where the next allocation
// takes its block go to the free list like all others: the owner may be
// taking blocks from that range, so only its own allocations move it.
void merge_leaves_the_bump_range() {
    if (!Heap::native_allocation()) return;
    Heap heap;
    heap.track_gc_writes();
    heap.create_object(1, 1);
    // The last entries of the class, up to the block it takes next.
    const auto dead = heap.create_object(1, 1);
    for (int i = 0; i < 300; ++i) heap.create_object(1, 1);
    heap.mark_page(1);
    const auto c = Heap::allocator_class_of(Heap::object_block_bytes(1));
    const auto* pool = heap.native_allocator();
    const auto* next = pool->next[c];
    const auto* end = pool->end[c];
    Heap::SweepBatch batch;
    check(heap.sweep_pages(batch) == 301 * 2 && batch.pages() != 0 && !heap.find(dead), "the detached entries");
    batch.sweep();
    batch.merge(heap);
    check(pool->next[c] == next && pool->end[c] == end, "a detached sweep moved the owner's bump range");
    check(pool->free[c] != nullptr, "a detached sweep's blocks are on the free list");
    check(heap.check().empty(), "invariants after a sweep up to the bump range");
}

// The owner sweeps and joins free runs while a helper sweeps a batch whose dead
// blocks lie in the same chunks. Nothing orders the two but the helper's end:
// ThreadSanitizer reports what both would touch.
void joining_beside_a_helper() {
    if (!Heap::native_allocation()) return;
    const auto c = Heap::allocator_class_of(Heap::object_block_bytes(1));
    for (int round = 0; round < 40; ++round) {
        Heap heap;
        heap.track_gc_writes();
        const auto* pool = heap.native_allocator();
        std::vector<std::uint64_t> own;
        std::vector<std::uint64_t> live;
        // Few of these live, so that their pages go to the helper. The owner's
        // blocks after them are around the middle of a chunk, where its sweep
        // looks whether joining is worth it.
        const auto size = Heap::allocator_class_size(c);
        const auto others = 3 * ((Heap::chunk_size() - 64) / size) + Heap::chunk_size() / 2 / size - 128;
        for (std::size_t i = 0; i < others; ++i) {
            const auto h = heap.create_object(1, 1);
            if (i % 64 == 0) live.push_back(h);
        }
        for (int i = 0; i < 256; ++i) own.push_back(heap.create_object(1, 1));
        while (pool->next[c] != pool->end[c]) live.push_back(heap.create_object(1, 1));
        for (const auto* handles : {&own, &live})
            for (const auto h : *handles) heap.mark_page(h);
        Heap::SweepBatch batch;
        heap.sweep_pages(batch);
        check(batch.handles() > 3000, "the helper has entries to sweep");
        // Taken again from the last block to the first, and dead at once.
        const auto* before = pool->free[c];
        for (const auto h : own) heap.free(h);
        for (std::size_t i = 0; i < own.size(); ++i) heap.create_object(1, 1);
        check(pool->free[c] == before, "the freed blocks are taken");
        for (const auto h : live) heap.mark_in_page(h, heap.find(h));
        std::atomic<int> turn{0};
        std::thread helper([&] {
            turn.store(1, std::memory_order_relaxed);
            while (turn.load(std::memory_order_relaxed) != 2) std::this_thread::yield();
            batch.sweep();
        });
        while (turn.load(std::memory_order_relaxed) != 1) std::this_thread::yield();
        turn.store(2, std::memory_order_relaxed);
        heap.sweep_marked_pages(0, 0, [](std::uint64_t) {});
        std::size_t runs = 0;
        for (auto run = reinterpret_cast<std::uintptr_t>(pool->free[c]); run != reinterpret_cast<std::uintptr_t>(before); ++runs) {
            check(run != 0, "the owner's runs are ahead of the older ones");
            std::uintptr_t next = 0;
            std::memcpy(&next, reinterpret_cast<const void*>(run & ~std::uintptr_t{1}), sizeof next);
            run = next;
        }
        helper.join();
        batch.merge(heap);
        check(runs != 0 && runs <= 2, "the owner joined its runs");
        for (const auto h : live) check(!!heap.find(h), "a live entry");
        check(heap.check().empty(), "invariants after both sweeps of one heap");
    }
}

void mutations() {
    Heap heap;
    const auto object = heap.find(heap.create_object(0, 65));
    heap.set_field(object, 64, 1);
    check(!heap.gc_dirty(object), "serial store touched dirty bit");
    heap.track_gc_writes();
    const auto dirty = [&](Heap::Ref ref, const char* operation) {
        check(heap.gc_dirty(ref), operation);
        heap.clear_gc_dirty(ref);
        check(!heap.gc_dirty(ref), "clear");
    };
    heap.set_field(object, 64, 1);
    dirty(object, "equal store");
    heap.restore_field(object, 64, 0, false);
    dirty(object, "undo");
    check(!heap.initialized(object, 64), "initialization mask");
    heap.set_region(object);
    dirty(object, "region");
    check(heap.in_region(object), "region flag lost");

    const std::array<std::uint64_t, 2> words{1, 65536};
    const auto array = heap.find(heap.create_filled(EntryKind::Array, 1, ElementWidth::W1, 2, 0));
    dirty(array, "new array");
    heap.copy_in(array, words.data(), words.size(), ElementWidth::W8);
    dirty(array, "bulk widening");
    check(heap.element(array, 1) == words[1], "bulk payload");
    heap.set_element(array, 1, 0);
    dirty(array, "element");
    heap.copy_in(array, words.data(), words.size(), ElementWidth::W8);
    dirty(array, "same width bulk");

    const auto list = heap.find(heap.create_collection(EntryKind::List, 2, ElementWidth::W1, {}));
    dirty(list, "new list");
    heap.append(list, 1);
    dirty(list, "append");
    const auto text = heap.find(heap.create_text(EntryKind::Text, 3, "abc"));
    dirty(text, "new text");
    heap.append_byte_run(list, text, 0, 'a', 3);
    dirty(list, "byte run");
    check(!heap.gc_dirty(text), "source dirtied");
    heap.append(list, words[1]);
    dirty(list, "widening append");
    heap.remove(list, 1);
    dirty(list, "shift");
    heap.append_words(list, words);
    dirty(list, "aggregate append");
    heap.append_repeated(list, words, 20);
    dirty(list, "bulk append");
    heap.remove_words(list, 4, 2);
    dirty(list, "aggregate shift");
    check(heap.check().empty(), "header invariants");
}

void reserve() {
    Heap serial;
    Heap heap;
    check(!heap.needs_chunk_reserve(), "reserve enabled by default");
    heap.enable_chunk_reserve();
    const bool pooled = heap.needs_chunk_reserve();
    Heap::ChunkReserve pending;
    std::thread prepare([&] { pending = Heap::make_chunk_reserve(); });
    prepare.join();
    check(static_cast<bool>(pending) == pooled, "reserve availability");
    heap.publish_chunk_reserve(std::move(pending));
    check(!heap.needs_chunk_reserve() && heap.snapshot() == serial.snapshot(), "reserve publication");
    const auto allocate = [&](std::size_t fields) {
        check(heap.create_object(0, fields) == serial.create_object(0, fields), "handle order");
    };
    allocate(4096);
    const auto& stats = heap.allocation_stats();
    check(stats.large_blocks == 1 && stats.reserve_hits == 0, "large allocation consumed reserve");
    allocate(1);
    check(heap.needs_chunk_reserve() == pooled, "reserve consumption");
    allocate(2);
    for (int i = 0; i < 256; ++i) allocate(1);
    check(stats.page_refills == 2 && stats.chunk_refills == (pooled ? 2u : 0u) &&
          stats.reserve_hits == (pooled ? 1u : 0u), "refill counters");
    heap.publish_chunk_reserve(Heap::make_chunk_reserve());
    heap.publish_chunk_reserve(Heap::make_chunk_reserve());
    allocate(1);
    check(!heap.needs_chunk_reserve() && heap.snapshot() == serial.snapshot(), "bump allocation changed");
    const auto& inactive = serial.allocation_stats();
    check(!inactive.page_refills && !inactive.chunk_refills && !inactive.large_blocks && !inactive.reserve_hits,
          "serial counters");
}

void detached_old_generation() {
    Heap heap;
    heap.track_gc_writes();
    const auto frontier = heap.create_object(0, 1);
    const auto old = heap.find(frontier);
    const auto young = heap.find(heap.create_object(0, 1));
    heap.mark(old);
    heap.mark(young);
    detail::RetiredBlocks retired;
    heap.sweep_detached([](auto, auto) { check(false, "both objects survived"); }, retired, frontier);
    heap.clear_old_gen_dirty();
    heap.set_field(young, 0, frontier);
    check(!heap.old_gen_dirty(), "detached sweep promoted a young entry");
    heap.set_field(old, 0, heap.create_object(0, 0));
    check(heap.old_gen_dirty(), "detached sweep lost the old-to-young write barrier");
}

void aliases_and_sweep() {
    Heap heap;
    heap.track_gc_writes();
    const auto id = heap.create_object(0, 1);
    const auto ref = heap.find(id);
    heap.clear_gc_dirty(ref);
    const auto before = heap.storage_revision();
    const auto alias = heap.retain_storage(id, ref);
    check(heap.gc_dirty(ref) && heap.has_storage_aliases(), "publication");
    heap.clear_gc_dirty(ref);
    heap.set_field(heap.find(alias), 0, id);
    heap.free(alias);
    check(heap.gc_dirty(ref) && !heap.find(alias) && !heap.has_storage_aliases(), "alias removal");
    check(heap.storage_revision() == before + 1, "transient alias revision");
    const auto large = heap.create_object(1, 16384);
    const auto small = heap.create_object(1, 1);
    heap.mark(ref);
    std::vector<std::uint64_t> dropped;
    detail::RetiredBlocks retired;
    heap.sweep_detached([&](std::uint64_t handle, std::uint64_t cells) {
        dropped.push_back(handle);
        dropped.push_back(cells);
    }, retired);
    check(dropped == std::vector<std::uint64_t>{large, 16385, small, 2}, "sweep order and accounting");
    check(!heap.find(large) && !heap.find(small) && heap.find(id) == ref, "logical retirement");
    check(!heap.marked(ref) && heap.gc_dirty(ref), "mark clearing affected dirty bit");
    check(retired.bytes() == Heap::object_block_bytes(16384), "detached bytes");
    std::thread release([&] { retired.release(); });
    heap.set_field(ref, 0, 0);
    release.join();
    check(retired.empty() && heap.check().empty(), "post-release invariants");
}
// Fully dead, fully live, sparse, dense, explicitly freed, partially filled
// and prefetched pages in one cut. Keep mutating and allocating while the
// detached table is swept. The batch is deliberately bounded below the
// number of available pages so both reclamation paths must agree.
void page_sweep() {
    Heap heap;
    heap.track_gc_writes();
    heap.prefetch_handle_pages(100000);
    constexpr std::size_t rows = 40037;
    std::vector<Heap::Ref> survivors(rows + 1);
    std::uint64_t credit = 0, dead = 0;
    const std::array<std::uint64_t, 2> words{1, 2};
    for (std::size_t i = 1; i <= rows; ++i) {
        std::uint64_t id;
        if (i == 270) {
            id = heap.create_collection(EntryKind::List, 1, ElementWidth::W1, {});
            for (int j = 0; j < 117; ++j) heap.append(heap.find(id), 65536);
        } else if (i == 600) {
            id = heap.create_text(EntryKind::Bytes, 1, std::string(4095, 'a'));
        } else if (i % 31 == 0) {
            id = heap.create_filled(EntryKind::Array, 1, ElementWidth::W1, 16, 0);
            heap.set_element(heap.find(id), 15, 1024); // Separate widened buffer.
        } else if (i % 37 == 0) {
            auto parcel = Heap::FinalizedWideArray::build(1, words);
            id = heap.adopt_wide_array(std::move(*parcel));
        } else if (i % 41 == 0) {
            id = heap.create_text(EntryKind::Text, 1, "small text");
        } else {
            id = heap.create_object(1, 1 + i % 4);
        }
        check(id == i, "allocation order");
        if (i / 256 != 3 && i % 103 == 0) {
            heap.free(i);
        } else if (i / 256 == 3 || (i / 256 == 4 && i % 2) || i % 512 == 1 || i == rows) {
            survivors[i] = heap.find(id);
        } else {
            credit += heap.cells(heap.find(id));
            ++dead;
        }
    }
    for (std::size_t i = 1; i <= rows; ++i) {
        if (survivors[i]) check(heap.mark_page(i) && !heap.mark_page(i), "duplicate page mark");
    }
    Heap::SweepBatch batch;
    check(heap.sweep_pages(batch) == credit, "mixed page cell accounting");
    check(batch.pages() && batch.pages() <= 128 && batch.handles() < dead && batch.cells() < credit,
          "detachment limits or ineligible pages");
    std::thread worker([&] { batch.sweep(); });
    for (std::size_t i = 1; i <= rows; ++i) {
        const auto item = heap.find(i);
        check(item == survivors[i], "survivor changed or expired name resurrected");
        if (item && heap.kind(item) == EntryKind::Object) heap.set_field(item, 0, i);
    }
    for (std::size_t i = 1; i <= 4096; ++i)
        check(heap.create_object(1, 2) == rows + i, "frontier after sweep");
    worker.join();
    batch.merge(heap);
    check(heap.check().empty(), "free chain after sweep");
    for (unsigned i = 0; i < 18000; ++i) heap.create_object(1, 1 + i % 4);
    check(heap.check().empty(), "reclaimed block reuse");
    credit = 0;
    heap.for_each([&](auto, auto ref) { credit += heap.cells(ref); });
    check(heap.sweep_pages(batch) == credit && !heap.next_live(0), "marks leaked into next cut");
    batch.sweep();
    batch.merge(heap);
    check(heap.check().empty(), "empty frontier");
}

// A fallback must preserve the contributions of fixed-size survivors.
// Exercise an ordinary page and a mixed page whose last exclusion dies.
void fallback_charges() {
    for (const bool mixed : {false, true}) {
        Heap heap;
        const auto survivor = heap.create_object(1, 2);
        heap.track_gc_writes(); // Include a handle from before tracking.
        const auto hole = heap.create_object(1, 12);
        heap.create_object(1, 8);
        if (mixed) {
            const auto list = heap.create_collection(EntryKind::List, 1, ElementWidth::W8, {});
            heap.append(heap.find(list), survivor);
            heap.create_object(1, 4095);
        }
        heap.free(hole);
        heap.mark(heap.find(survivor));
        heap.sweep([](auto, auto) {});
        check(heap.check().empty(), "fallback survivor accounting");
        heap.create_object(1, 4094);
        Heap::SweepBatch batch;
        check(heap.sweep_pages(batch) == 4098 && batch.cells() == 4098 && batch.handles() == 2,
              "fallback survivors did not qualify for handoff");
        batch.sweep();
        batch.merge(heap);
        check(heap.check().empty(), "post-fallback handoff");
    }
}

// The verifier must reject a live header in a free chain even when the
// allocator spans several chunks. Never follow the deliberately bad link.
void verify_free_chains() {
    if (!Heap::native_allocation()) return;
    Heap heap;
    heap.track_gc_writes();
    const auto slot = Heap::allocator_class_of(Heap::object_block_bytes(4));
    auto& allocator = *heap.native_allocator();
    for (int i = 0; i < 4000; ++i) heap.create_object(1, 4);
    heap.free(1);
    check(heap.check().empty(), "valid free chain");
    auto* saved = allocator.free[slot];
    // The name of a run of one block (Heap::NativeAllocator).
    allocator.free[slot] = allocator.next[slot] - Heap::allocator_class_size(slot) + 1;
    check(heap.check().find("holds a live entry") != std::string::npos, "missed free/live overlap");
    allocator.free[slot] = saved;
}

void live_cursor() {
    Heap heap;
    for (unsigned i = 1; i <= 770; ++i) heap.create_object(0, 0);
    for (unsigned i = 1; i <= 770; ++i) {
        if (i != 1 && i != 254 && i != 256 && i != 768) heap.free(i);
    }
    check(heap.next_live(0) == 1 && heap.next_live(1) == 254, "holes within a page");
    check(heap.next_live(254) == 256 && heap.next_live(255) == 256, "first slot on next page");
    check(heap.next_live(256) == 768 && heap.next_live(511) == 768, "released page");
    // Simulate a restored checkpoint with no allocated pages in the tail.
    heap.native_allocator()->last = 1ull << 42;
    check(!heap.next_live(768) && !heap.next_live(1ull << 40) && !heap.next_live(UINT64_MAX),
          "sparse restored tail");
}

// The serial sweep counts a page's subtotal anew from its survivors. A list
// stays out of it, as everywhere else: the list can grow afterwards, and a
// later detached sweep must credit the cells it has then.
void charges_after_a_serial_sweep() {
    Heap heap;
    heap.track_gc_writes();
    for (int i = 0; i < 300; ++i) heap.create_object(1, 1);
    const std::vector<std::uint64_t> cells(100, 7);
    const auto id = heap.create_collection(EntryKind::List, 2, ElementWidth::W8, cells);
    const auto dead = heap.create_object(1, 1);
    for (int i = 0; i < 300; ++i) heap.create_object(1, 1);
    const auto last = heap.create_object(1, 1);
    for (std::uint64_t h = 1; h <= last; ++h) {
        if (h != dead) heap.mark(heap.find(h));
    }
    std::uint64_t dropped = 0;
    heap.sweep_young(0, [&](std::uint64_t, std::uint64_t count) { dropped += count; });
    check(dropped == 2 && !heap.find(dead), "serial sweep");
    check(heap.check().empty(), "page charge after a serial sweep");
    const auto list = heap.find(id);
    for (int i = 0; i < 1000; ++i) heap.append(list, 7);
    Heap::SweepBatch batch;
    check(heap.sweep_pages(batch) == 601 * 2 + 1 + 1100, "credit for a list that grew after a serial sweep");
    batch.sweep();
    batch.merge(heap);
    check(heap.check().empty(), "invariants after both sweeps");
}

void page_boundaries() {
    for (unsigned count : {1, 254, 255, 256, 257, 511, 512, 513}) {
        Heap heap;
        heap.track_gc_writes();
        Heap::SweepBatch batch;
        for (unsigned i = 0; i < count; ++i) heap.create_object(1, 1);
        check(heap.sweep_pages(batch) == count * 2 && batch.handles() == count,
              "boundary submission");
        const auto h = heap.create_object(1, 1);
        check(h == count + 1 && heap.next_live(0) == h, "frontier reuse");
        batch.sweep();
        batch.merge(heap);
        check(heap.check().empty(), "page boundary invariants");
    }
}
} // namespace

int main() {
    merge_leaves_the_bump_range();
    joining_beside_a_helper();
    mutations();
    reserve();
    detached_old_generation();
    aliases_and_sweep();
    page_sweep();
    live_cursor();
    page_boundaries();
    charges_after_a_serial_sweep();
    fallback_charges();
    verify_free_chains();
    for (const auto marks : {Marks::Whole, Marks::WholeOld, Marks::Minor, Marks::Moved, Marks::Entries}) {
        for (const bool large : {false, true}) charges_after_a_sweep(marks, large);
    }
}
