// The NVM heap (src/nvm/heap.hpp) through its interface only: every
// operation on every entry kind, at boundary sizes, reference traversal,
// sweeping, and the cell accounting of each kind.

#include "ir-optimization/support.hpp"
#include "allocation_fault.hpp"
#include "nvm/addressable.hpp"
#include "nvm/heap.hpp"
#include "nvm/mark_probe.hpp"
#include "nvm/released_handles.hpp"

#include <algorithm>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(NEURA_HEAP_ANNOTATE_LISTS) && !defined(_WIN32)
#include <sys/wait.h>
#endif
#if !defined(_WIN32)
#include <unistd.h>
#endif
#if defined(__linux__)
#include <sys/resource.h>
#endif
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#ifdef NEURA_HEAP_FLAT_TABLE
#include <sys/mman.h>
#endif

namespace neura::testing {
namespace {

using nvm::ElementWidth;
using nvm::EntryKind;
using nvm::Heap;

Heap::Ref live(const Heap& heap, std::uint64_t handle) {
    const auto ref = heap.find(handle);
    check(static_cast<bool>(ref), "handle " + std::to_string(handle) + " is live");
    return ref;
}

std::vector<std::uint64_t> elements_of(const Heap& heap, Heap::Ref ref) {
    std::vector<std::uint64_t> out;
    for (std::size_t i = 0; i < heap.length(ref); ++i) out.push_back(heap.element(ref, i));
    return out;
}

} // namespace

#ifdef NEURA_HEAP_FLAT_TABLE
// The bytes of the heap's flat handle table that are in memory, up to the last
// handle: what the system holds, not what the heap believes.
std::size_t resident_table_bytes(const Heap& heap) {
    const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    const auto bytes = static_cast<std::size_t>(heap.last_handle() + 1) * sizeof(std::uint64_t);
    std::vector<unsigned char> present((bytes + page - 1) / page);
    void* table = nullptr;
    std::memcpy(&table, &heap.handle_table()->flat, sizeof table);
#ifdef MADV_COLLAPSE
    // What the system may do at any time where a mapping asks for huge pages:
    // join the pages of a stretch, with those that are not in memory. Refused
    // where it does not ask, and by a system without them.
    constexpr std::size_t huge = std::size_t{2} << 20;
    for (std::size_t at = 0; at < bytes; at += huge) (void)::madvise(static_cast<char*>(table) + at, huge, MADV_COLLAPSE);
#endif
    check_equal(::mincore(table, bytes, present.data()), 0, "the table is mapped");
    return static_cast<std::size_t>(std::count_if(present.begin(), present.end(), [](auto p) { return (p & 1) != 0; })) * page;
}

// Handles are not assigned again, so a program that runs on writes ever new
// stretches of the handle table. Those whose entries are gone go back to the
// system, however few of them each collection leaves and however it sweeps.
NEURA_TEST(heap, the_handle_table_stays_small_while_the_live_entries_do) {
    enum class Way { Pages, Entries, Young, Batch, Detached, Slices, Single };
    struct Shape {
        const char* name;
        std::function<std::uint64_t(Heap&)> make;
    };
    const std::vector<Shape> shapes{
        {"small objects", [](Heap& heap) { return heap.create_object(1, 2); }},
        {"large objects", [](Heap& heap) { return heap.create_object(1, 40); }},
        {"small lists", [](Heap& heap) { return heap.create_filled(EntryKind::List, 8, ElementWidth::W8, 6, 1); }},
        {"lists past the pool", [](Heap& heap) { return heap.create_filled(EntryKind::List, 8, ElementWidth::W8, 300, 1); }},
        {"texts", [](Heap& heap) { return heap.create_text(EntryKind::Text, 2, "some text"); }},
    };
    const std::vector<std::pair<const char*, Way>> ways{
        {"page marks", Way::Pages}, {"entry marks", Way::Entries}, {"young entries", Way::Young}, {"a batch", Way::Batch},
        {"detached blocks", Way::Detached}, {"slices", Way::Slices}, {"single frees", Way::Single}};
    constexpr std::uint64_t per_round = 345, rounds = 900, kept = 64;
    for (const auto& shape : shapes) {
        for (const auto& [name, way] : ways) {
            const auto label = std::string(shape.name) + ", " + name;
            Heap heap;
            heap.prepare_native_handles();
            if (heap.mapped_handles() == 0) return;
            if (way == Way::Batch) heap.track_gc_writes();
            const auto forever = shape.make(heap);
            std::uint64_t frontier = 0, dropped = 0;
            for (std::uint64_t round = 0; round < rounds; ++round) {
                for (std::uint64_t i = 0; i < per_round; ++i) shape.make(heap);
                const auto last = heap.last_handle();
                std::vector<std::uint64_t> alive;
                if (forever > frontier || way != Way::Young) alive.push_back(forever);
                for (auto h = last - kept + 1; h <= last; ++h) alive.push_back(h);
                const auto count = [&](auto&&...) { ++dropped; };
                if (way == Way::Single) {
                    std::uint64_t at = 0;
                    std::vector<std::uint64_t> dead;
                    while (const auto h = heap.next_live(at)) {
                        at = h;
                        if (!std::ranges::binary_search(alive, h)) dead.push_back(h);
                    }
                    for (const auto h : dead) heap.free(h);
                    continue;
                }
                if (way == Way::Batch) {
                    for (const auto h : alive) heap.mark_page(h);
                    Heap::SweepBatch batch;
                    heap.sweep_pages(batch);
                    batch.sweep();
                    batch.merge(heap);
                    continue;
                }
                // Every eighth sweep is of the whole heap, so that what a
                // young one keeps does not live on.
                const bool young = way == Way::Young && round % 8 != 0;
                if (way == Way::Young && !young && forever <= frontier) alive.insert(alive.begin(), forever);
                for (const auto h : alive) {
                    if (way == Way::Pages) heap.mark_in_page(h, live(heap, h));
                    else heap.mark(live(heap, h));
                }
                if (way == Way::Pages) heap.sweep_marked_pages(0, 0, count);
                else if (young) heap.sweep_young(frontier, count);
                else if (way == Way::Detached) {
                    nvm::detail::RetiredBlocks retired;
                    heap.sweep_detached(count, retired);
                } else if (way == Way::Slices) {
                    std::size_t next = 0;
                    while (!heap.sweep_old_slice(next, last, 1, count)) {}
                } else heap.sweep(count);
                frontier = last;
            }
            check_equal(heap.check(), std::string(), label + ": consistent");
            check(static_cast<bool>(heap.find(forever)) && static_cast<bool>(heap.find(heap.last_handle())),
                  label + ": the live entries are there");
            const auto resident = resident_table_bytes(heap);
            // A page for the first entry, and those of the last nine rounds.
            const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
            check(resident <= 3 * page + 9 * per_round * sizeof(std::uint64_t), label + ": " + std::to_string(resident) + " bytes of the handle table in memory after " +
                                             std::to_string(heap.last_handle()) + " handles");
        }
    }
    // The first stretch of 2 MiB stays until the handles have left it: a table
    // that ends within it is written again for the next heap.
    {
        constexpr std::uint64_t stretch = (std::uint64_t{2} << 20) / sizeof(std::uint64_t);
        Heap heap;
        heap.prepare_native_handles();
        const auto collect = [&] {
            const auto last = heap.last_handle();
            heap.mark_in_page(last, live(heap, last));
            heap.sweep_marked_pages(0, 0, [](std::uint64_t) {});
        };
        while (heap.last_handle() + 1 < stretch) {
            for (int i = 0; i < 4096 && heap.last_handle() + 1 < stretch; ++i) heap.create_object(1, 2);
            collect();
        }
        check_equal(resident_table_bytes(heap), std::size_t{2} << 20, "the first stretch stays");
        for (int i = 0; i < 1024; ++i) heap.create_object(1, 2);
        collect();
        const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
        const auto resident = resident_table_bytes(heap);
        check(resident <= 2 * page, std::to_string(resident) + " bytes of the handle table in memory past the first stretch");
        check_equal(heap.check(), std::string(), "consistent past the first stretch");
    }
    // A first collection far past that stretch returns what lies behind it too.
    {
        Heap heap;
        heap.prepare_native_handles();
        while (heap.last_handle() < 600'000) heap.create_object(1, 2);
        const auto last = heap.last_handle();
        heap.mark_in_page(last, live(heap, last));
        heap.sweep_marked_pages(0, 0, [](std::uint64_t) {});
        const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
        const auto resident = resident_table_bytes(heap);
        check(resident <= 2 * page, std::to_string(resident) + " bytes of the handle table in memory after a late first collection");
        check_equal(heap.check(), std::string(), "consistent after a late first collection");
    }
    // Entries that live on far apart hold a page of the system's each, and not
    // the stretch between them: 300 of them, over several stretches of 2 MiB.
    for (const auto way : {Way::Pages, Way::Single}) {
        constexpr std::uint64_t apart = 4096, lasting = 300;
        Heap heap;
        heap.prepare_native_handles();
        for (std::uint64_t kept_entries = 0; kept_entries < lasting; ++kept_entries) {
            const auto first = heap.last_handle() + 1;
            while (heap.last_handle() < first + apart - 1) heap.create_object(1, 2);
            if (way == Way::Single) {
                for (auto h = first + 1; h < first + apart; ++h) heap.free(h);
                continue;
            }
            for (auto h = first; ; h -= apart) {
                heap.mark_in_page(h, live(heap, h));
                if (h == 1) break;
            }
            heap.sweep_marked_pages(0, 0, [](std::uint64_t) {});
        }
        check_equal(heap.check(), std::string(), "consistent with entries far apart");
        const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
        const auto resident = resident_table_bytes(heap);
        check(resident <= (lasting + 2) * page, std::to_string(resident) + " bytes of the handle table in memory for " +
                                                    std::to_string(lasting) + " entries far apart");
    }
}
#endif

NEURA_TEST(heap, handles_count_up_and_are_never_reused) {
    Heap heap;
    check(!heap.find(0) && !heap.find(1) && heap.last_handle() == 0, "an empty heap names nothing");
    check_equal(heap.next_live(0), std::uint64_t{0}, "an empty heap has no live handle");
    const auto a = heap.create_object(7, 0);
    const auto b = heap.create_text(EntryKind::Text, 3, "x");
    check_equal(a, std::uint64_t{1}, "first handle");
    check_equal(b, std::uint64_t{2}, "second handle");
    heap.free(a);
    check(!heap.find(a), "a freed handle is not live");
    const auto c = heap.create_object(7, 1);
    check_equal(c, std::uint64_t{3}, "a freed handle is not reused");
    check_equal(heap.last_handle(), std::uint64_t{3}, "last handle");
    check(!heap.find(4) && !heap.find(std::numeric_limits<std::uint64_t>::max()), "unassigned handles");
    check_equal(heap.next_live(0), b, "first live handle");
    check_equal(heap.next_live(b), c, "next live handle");
    check_equal(heap.next_live(c), std::uint64_t{0}, "no live handle after the last");
}

NEURA_TEST(heap, delayed_mapping_preserves_first_page_and_holes) {
    for (const bool enter_native : {false, true}) {
        Heap heap;
        const auto keep = heap.create_object(1, 1);
        const auto ref = live(heap, keep);
        const auto drop = heap.create_text(EntryKind::Text, 3, "drop");
        heap.free(drop);
        check(heap.mapped_handles() == 0, "small heap needs no flat mapping");
        if (enter_native) heap.prepare_native_handles();
        while (heap.last_handle() <= Heap::handle_page_mask()) heap.create_object(1, 0);
        check(live(heap, keep) == ref && !heap.find(drop), "publish existing slots including holes");
        check(!heap.find(0) && !heap.find(heap.last_handle() + 1), "reserved slots stay empty");
        heap.free(keep);
        check(!heap.find(keep), "free after publishing the mapping");
        check(heap.check().empty(), "consistent after publishing the mapping");
    }
}

NEURA_TEST(heap, sequence_barriers_remember_each_old_owner_until_promotion) {
    Heap heap;
    const auto list = heap.create_filled(EntryKind::List, 1, ElementWidth::W8, 1, 0);
    const auto array = heap.create_filled(EntryKind::Array, 1, ElementWidth::W8, 1, 0);
    heap.flag_old_through(array);
    const auto young = heap.create_filled(EntryKind::List, 1, ElementWidth::W8, 1, 0);
    heap.set_element(live(heap, young), 0, list);
    check(!heap.old_gen_dirty(), "writing a young sequence needs no old scan");
    heap.set_element(live(heap, list), 0, young);
    heap.append(live(heap, list), young);
    heap.set_element(live(heap, array), 0, young);
    check(!heap.old_elements_written() && !heap.old_writes_dirty(), "known owners avoid both coarse scans");
    std::vector<Heap::Ref> logged;
    heap.visit_old_log([&](Heap::Ref ref) { logged.push_back(ref); });
    check(logged == std::vector{live(heap, list), live(heap, array)}, "growth and overwrite share one entry");
    heap.take_old_log([](Heap::Ref) {});
    check(!heap.old_gen_dirty(), "promotion drains the log");
    heap.append(live(heap, list), array);
    check(heap.old_gen_dirty(), "after promotion the owner can be logged again");
    heap.free(list);
    heap.visit_old_log([](Heap::Ref) { check(false, "a freed owner stayed in the log"); });
    check(heap.old_writes_dirty(), "an exact old generation must observe the free");
}

NEURA_TEST(heap, retained_cell_storage_has_independent_reachability) {
    Heap heap;
    const auto cell = heap.create_object(7, 1);
    const auto entry = live(heap, cell);
    const auto storage = heap.retain_storage(cell, entry);
    check(storage != cell && heap.is_storage_handle(storage), "the storage has a separate managed handle");
    const auto second = heap.retain_storage(cell, entry);
    check(second > storage && heap.is_storage_handle(second), "each retain of the Cell reserves a fresh storage handle");
    check_equal(heap.retain_storage(storage, live(heap, storage)), storage, "cloning reuses the storage handle");
    check(heap.storage_group(cell) == std::vector<std::uint64_t>{cell, storage, second}, "one group holds every handle");
    check_equal(heap.check(), std::string(), "the groups are consistent");
    heap.set_field(live(heap, storage), 0, 42);
    check_equal(heap.field(entry, 0), std::uint64_t{42}, "the Cell sees a write through its storage alias");
    check_equal(heap.field(live(heap, second), 0), std::uint64_t{42}, "every storage alias sees the write");
    check_equal(heap.cells_released_by(cell, entry), std::uint64_t{0}, "destroying the Cell releases no shared cells");
    heap.free(cell);
    check(!heap.find(cell), "the destroyed Cell handle is invalid");
    check(heap.storage_group(storage) == std::vector<std::uint64_t>{storage, second}, "the storage handles remain grouped");
    check_equal(heap.field(live(heap, storage), 0), std::uint64_t{42}, "the storage remains live");
    check(heap.mark(storage, live(heap, storage)), "a retained handle can be a root");
    std::uint64_t reclaimed = 0;
    const auto record = [&](std::uint64_t, std::uint64_t cells) { reclaimed += cells; };
    heap.sweep(record);
    check(!heap.find(second), "the unrooted storage handle is collected");
    check_equal(reclaimed, std::uint64_t{0}, "the rooted storage remains allocated");
    check(heap.storage_group(storage) == std::vector<std::uint64_t>{storage}, "the survivor is a storage handle alone");
    check_equal(heap.check(), std::string(), "the survivor carries no mark after the sweep");
    heap.sweep(record);
    check(!heap.find(storage), "the unreachable storage handle is collected");
    check_equal(reclaimed, std::uint64_t{2}, "the last handle releases the allocation exactly once");
    check(heap.storage_group(storage).empty(), "no group remains");
}

#ifndef NEURA_WASM_RUNTIME
NEURA_TEST(heap, background_mark_checks_exact_snapshot_reachability) {
    using nvm::detail::MarkProbe;
    using nvm::detail::MarkSnapshot;
    auto snapshot = std::make_shared<MarkSnapshot>();
    // Two reachable nodes in a cycle; stale and nil edges; two dead nodes
    // form a disconnected cycle. Duplicates and sparse handles add no roots.
    snapshot->nodes = {{3, 0, 3}, {9, 3, 4}, {100, 4, 5}, {105, 5, 6}};
    snapshot->edges = {9, 0, 77, 3, 105, 100};
    snapshot->roots = {0, 3, 3, 7};
    MarkProbe probe;
    check(probe.start(snapshot, {3, 9}), "the immutable snapshot starts an off-thread check");
    check(!probe.start(snapshot, {3, 9}), "one epoch at a time, even if the helper finished");
    check(probe.finish(true) == MarkProbe::Result::Match, "live cycle survives and dead cycle is ignored");
    check(probe.start(snapshot, {3, 9, 100}), "the same verifier can start a second epoch");
    check(probe.finish(true) == MarkProbe::Result::Mismatch, "an incorrect oracle set is rejected");
}

NEURA_TEST(heap, background_release_owns_and_drains_detached_batches) {
    using nvm::detail::RetiredBlocks;
    nvm::detail::SweepReclaimer helper;
    RetiredBlocks batch;
    const auto add_block = [&](std::size_t size) {
        void* block = ::operator new(size);
        if (!batch.add(block, size)) {
            ::operator delete(block);
            return false;
        }
        return true;
    };
    check(!add_block(RetiredBlocks::minimum_block - 1), "small blocks stay with the producer");
    check(add_block(RetiredBlocks::maximum_bytes), "a batch accepts exactly its budget");
    check(!add_block(RetiredBlocks::minimum_block), "a batch never exceeds its budget");
    const auto submits_soon = [&] {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        do {
            if (helper.submit(batch)) return true;
            std::this_thread::yield();
        } while (std::chrono::steady_clock::now() < until);
        return false;
    };
    check(submits_soon() && batch.empty(), "the worker takes ownership of the first batch");
    check(add_block(RetiredBlocks::minimum_block), "the producer can stage a second batch");
    check(submits_soon() && batch.empty(), "the worker accepts another batch after draining the first");
    // Destruction must drain the accepted work, including a pending batch.
}

NEURA_TEST(heap, destroying_live_pages_leaves_the_next_heap_empty_slots) {
    // Leave the handles live until destruction. A large list buffer is
    // independent of its pooled header, even on an otherwise regular page.
    for (int pass = 0; pass < 6; ++pass) {
        Heap heap;
        const auto first = heap.create_object(7, 2);
        check_equal(first, std::uint64_t{1}, "fresh numbering");
        check_equal(heap.check(), std::string(), "no entries left in the reused page");
        for (int i = 0; i < 530; ++i) heap.create_object(7, 2);
        if (pass % 3 != 0) {
            heap.create_filled(EntryKind::List, 8, ElementWidth::W1, 64, 9);
            heap.create_filled(EntryKind::List, 8, ElementWidth::W8, 257, 42);
        }
        if (pass % 3 == 2) {
            heap.retain_storage(first, live(heap, first));
            const auto array = heap.create_filled(EntryKind::Array, 8, ElementWidth::W1, 100, 1);
            heap.set_element(live(heap, array), 99, 1024);
            heap.create_text(EntryKind::Text, 2, std::string(4096, 'a'));
        }
        check_equal(heap.check(), std::string(), "consistent before destruction");
    }
}

// A heap below 256 handles has no flat table: its one handle page holds the
// slots itself, and the next heap takes the page over.
NEURA_TEST(heap, destroying_a_small_heap_leaves_the_next_one_empty_slots) {
    for (int pass = 0; pass < 6; ++pass) {
        Heap heap;
        check_equal(heap.create_object(7, 2), std::uint64_t{1}, "fresh numbering");
        check_equal(heap.check(), std::string(), "no entries left in the reused page");
        check(heap.next_live(1) == 0, "no other entry");
        for (int i = 0; i < 199; ++i) heap.create_object(7, 2);
        check_equal(heap.mapped_handles(), std::uint64_t{0}, "no flat table");
    }
}

#if defined(__GLIBC__) && !defined(NEURA_HEAP_ADDRESS_SANITIZER)
// Texts and bytes past the pool's largest block are given back one by one, also
// on pages of a heap with no alias and no widened array.
NEURA_TEST(heap, destroying_a_heap_returns_its_large_texts) {
    if (!Heap::native_allocation()) return;
    // Blocks this large are mappings of their own, which mallinfo2() counts.
    constexpr std::size_t bytes = std::size_t{40} << 20;
    const auto before = ::mallinfo2().hblkhd;
    for (int pass = 0; pass < 3; ++pass) {
        Heap heap;
        for (int i = 0; i < 300; ++i) heap.create_object(7, 2);
        heap.create_text(EntryKind::Text, 2, std::string(bytes, 'a'));
        heap.create_text(EntryKind::Bytes, 3, std::string(bytes, 'b'));
        if (::mallinfo2().hblkhd < before + 2 * bytes) return; // another allocator
    }
    check(::mallinfo2().hblkhd < before + bytes, "all are given back");
}
#endif

NEURA_TEST(heap, background_release_preserves_handle_and_alias_semantics) {
    Heap heap;
    const auto cell = heap.create_object(7, 12'000);
    const auto alias = heap.retain_storage(cell, live(heap, cell));
    heap.set_field(live(heap, cell), 10, 42);
    const std::string data(96 * 1024, 'a');
    const auto kept = heap.create_text(EntryKind::Text, 2, data);
    const auto dead = heap.create_text(EntryKind::Text, 2, data);
    const auto list = heap.create_filled(EntryKind::List, 8, ElementWidth::W1, data.size(), 11);
    const auto grown = heap.create_filled(EntryKind::Array, 8, ElementWidth::W1, data.size(), 1);
    heap.set_element(live(heap, grown), data.size() - 1, 1024); // Detached widened buffer and original array.
    check(heap.mark(alias, live(heap, alias)) && heap.mark(live(heap, kept)), "mark the live handles");
    std::vector<std::pair<std::uint64_t, std::uint64_t>> removed;
    const auto on_drop = [&](std::uint64_t handle, std::uint64_t cells) { removed.emplace_back(handle, cells); };
    heap.sweep(on_drop, true);
    check(removed == decltype(removed){{cell, 0}, {dead, data.size() + 1}, {list, data.size() + 1},
                                        {grown, data.size() + 1}}, "drop order and charged cells are unchanged");
    check(!heap.find(cell) && !heap.find(dead) && !heap.find(list) && !heap.find(grown),
          "the VM invalidates all dead handles immediately");
    check_equal(heap.field(live(heap, alias), 10), std::uint64_t{42}, "the live alias still owns the entry");
    check_equal(heap.text(live(heap, kept)), std::string_view(data), "live text is untouched");
    removed.clear();
    heap.sweep(on_drop, true);
    check(removed == decltype(removed){{alias, 12'001}, {kept, data.size() + 1}}, "last alias owns the final charge");
    const auto replacement = heap.create_text(EntryKind::Text, 2, data);
    check(replacement > grown && !heap.find(alias), "retirement never recycles a handle");
    check_equal(heap.check(), std::string(), "heap remains consistent while detached storage is freed");
}
#endif

NEURA_TEST(heap, collecting_an_unreachable_storage_alias_preserves_the_cell) {
    Heap heap;
    const auto cell = heap.create_object(7, 1);
    const auto entry = live(heap, cell);
    const auto storage = heap.retain_storage(cell, entry);
    check(heap.mark(cell, entry), "the Cell alone is a root");
    std::vector<std::pair<std::uint64_t, std::uint64_t>> swept;
    heap.sweep([&](std::uint64_t handle, std::uint64_t cells) { swept.emplace_back(handle, cells); });
    check(swept == std::vector<std::pair<std::uint64_t, std::uint64_t>>{{storage, 0}},
          "collecting the alias accounts for no storage cells");
    check(live(heap, cell) == entry, "the Cell is still live");
    check(heap.storage_group(cell).empty() && !heap.is_storage_handle(cell), "the Cell is an ordinary handle again");
    const auto replacement = heap.retain_storage(cell, entry);
    check(replacement > storage, "a later pointer gets a fresh handle");
    check(heap.mark(replacement, live(heap, replacement)), "mark the replacement as the only root");
    swept.clear();
    heap.sweep([&](std::uint64_t handle, std::uint64_t cells) { swept.emplace_back(handle, cells); });
    check(swept == std::vector<std::pair<std::uint64_t, std::uint64_t>>{{cell, 0}},
          "sweeping the original handle carries forward the storage root");
    check(live(heap, replacement) == entry, "the original storage remains live");
    check_equal(heap.check(), std::string(), "the replacement alone is consistent");
}

// Whether a collection swept an earlier storage handle must not change
// how many handles a later retain consumes.
NEURA_TEST(heap, retaining_consumes_handles_independently_of_collection) {
    const auto run = [](bool collect) {
        Heap heap;
        const auto cell = heap.create_object(7, 1);
        heap.retain_storage(cell, live(heap, cell));
        if (collect) {
            check(heap.mark(cell, live(heap, cell)), "only the Cell is a root");
            heap.sweep([](std::uint64_t, std::uint64_t) {});
        }
        const auto again = heap.retain_storage(cell, live(heap, cell));
        const auto next = heap.create_object(7, 1);
        check_equal(heap.check(), std::string(), "the heap is consistent");
        return std::array<std::uint64_t, 3>{again, next, heap.last_handle()};
    };
    check(run(true) == run(false), "the retain and the next allocation get the same handles with or without a sweep");
}

NEURA_TEST(heap, a_storage_group_of_three_keeps_one_mark_per_handle) {
    Heap heap;
    const auto cell = heap.create_object(7, 1);
    const auto entry = live(heap, cell);
    const auto first = heap.retain_storage(cell, entry);
    const auto second = heap.retain_storage(cell, entry);
    const auto words = heap.snapshot();
    const std::vector<std::uint64_t> group{1, cell, 3, cell, 0, first, 1, second, 1};
    check(std::search(words.begin(), words.end(), group.begin(), group.end()) != words.end(),
          "the snapshot records the storage group and its storage flags");
    check(heap.mark(second, live(heap, second)), "only the last storage handle is a root");
    check(!heap.mark(second, live(heap, second)), "a second mark of the same handle reports it marked");
    std::vector<std::pair<std::uint64_t, std::uint64_t>> swept;
    heap.sweep([&](std::uint64_t handle, std::uint64_t cells) { swept.emplace_back(handle, cells); });
    check(swept == std::vector<std::pair<std::uint64_t, std::uint64_t>>{{cell, 0}, {first, 0}},
          "the unrooted handles release no shared cells");
    check(live(heap, second) == entry, "the rooted storage handle keeps the entry");
    check_equal(heap.check(), std::string(), "the survivor's mark was consumed by the sweep");
    swept.clear();
    heap.sweep([&](std::uint64_t handle, std::uint64_t cells) { swept.emplace_back(handle, cells); });
    check(swept == std::vector<std::pair<std::uint64_t, std::uint64_t>>{{second, 2}},
          "the last handle releases the entry's cells once");
}

NEURA_TEST(heap, pages_are_released_and_handles_stay_ordered) {
    // More handles than one page holds; free a whole page, then walk.
    Heap heap;
    std::vector<std::uint64_t> handles;
    for (int i = 0; i < 700; ++i) handles.push_back(heap.create_filled(EntryKind::Array, 1, ElementWidth::W8, 1, i));
    // Handles 1 to 255 fill the first page; 256 starts the second.
    for (std::size_t i = 0; i < 255; ++i) heap.free(handles[i]);
    heap.free(handles[300]);
    std::vector<std::uint64_t> walked;
    heap.for_each([&](std::uint64_t handle, Heap::Ref ref) {
        check_equal(heap.element(ref, 0), handle - 1, "entry of handle " + std::to_string(handle));
        walked.push_back(handle);
    });
    check_equal(walked.size(), std::size_t{444}, "live entries");
    check_equal(walked.front(), std::uint64_t{256}, "first live handle");
    check(std::find(walked.begin(), walked.end(), 301) == walked.end(), "a freed handle inside a page");
    std::uint64_t at = 0;
    for (const auto handle : walked) {
        at = heap.next_live(at);
        check_equal(at, handle, "next_live follows for_each");
    }
    check_equal(heap.next_live(at), std::uint64_t{0}, "after the last");
    check_equal(heap.create_object(1, 0), std::uint64_t{701}, "the next handle after a released page");
}

#if defined(__linux__) && !defined(NEURA_HEAP_ADDRESS_SANITIZER)
NEURA_TEST(heap, a_heap_may_outlive_the_caches_of_its_thread) {
    // A thread_local owner that is older than the thread's first heap is
    // destroyed after the heap's thread caches. What its heap holds must be
    // freed then, not put into them: into an ended cache that was empty it
    // is lost, and into one that held something it is written through a
    // dangling pointer.
    struct Owner {
        std::optional<Heap> heap;
    };
    const auto resident = [] {
        std::ifstream statm("/proc/self/statm");
        std::uint64_t total = 0, pages = 0;
        statm >> total >> pages;
        return pages * static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE));
    };
    const auto run = [](int threads, bool fill_caches) {
        const auto fill = [](Heap& heap) {
            while (heap.last_handle() < 60'000) heap.create_object(0, 2);
        };
        for (int i = 0; i < threads; ++i) {
            std::thread([&] {
                thread_local Owner owner;
                if (fill_caches) fill(owner.heap.emplace());
                fill(owner.heap.emplace());
            }).join();
        }
    };
    for (const bool fill_caches : {false, true}) {
        run(20, fill_caches);
        const auto before = resident();
        run(200, fill_caches);
        const auto after = resident();
        check(after < before + (std::uint64_t{32} << 20),
              "200 threads left " + std::to_string((after - std::min(before, after)) >> 20) + " MB");
    }
}

// Past util::huge_page_threshold a heap takes its blocks from large pages. It
// looks the same as any other, gives them back when it ends, and says so when
// the system has no memory for one more.
NEURA_TEST(heap, a_large_heap_takes_large_pages_and_gives_them_back) {
    const auto status = [](const std::string& name) {
        std::ifstream file("/proc/self/status");
        for (std::string line; std::getline(file, line);) {
            if (line.starts_with(name + ":")) return std::stoull(line.substr(name.size() + 1)) << 10;
        }
        return 0ULL;
    };
    constexpr std::uint64_t fields = 20;
    constexpr std::uint64_t block = 24 + 8 + 8 * fields;
    const auto grow = [](Heap& heap, std::uint64_t bytes) {
        const auto last = heap.last_handle() + bytes / block;
        while (heap.last_handle() < last) heap.create_object(0, fields);
    };
    // Ends inside a small group, at the first large one, and past several.
    const auto round = [&] {
        for (const std::uint64_t megabytes : {1, 8, 9, 11, 25}) {
            Heap heap;
            const auto baseline = heap.text_counters();
            heap.create_object(0, fields);
            const auto kept = heap.watermark();
            grow(heap, megabytes << 20);
            check_equal(heap.check(), std::string{}, std::to_string(megabytes) + " MB");
            for (std::uint64_t handle = 2; handle <= heap.last_handle(); handle += 2) heap.free(handle);
            grow(heap, megabytes << 19);
            check_equal(heap.check(), std::string{}, std::to_string(megabytes) + " MB, filled again");
            heap.reset_above(kept, baseline);
            grow(heap, megabytes << 20);
            check_equal(heap.check(), std::string{}, std::to_string(megabytes) + " MB after a reset");
        }
    };
    round();
    const auto mapped = status("VmSize");
    const auto resident = status("VmRSS");
    for (int i = 0; i < 6; ++i) round();
    check(status("VmSize") < mapped + (std::uint64_t{8} << 20), "the mappings go with their heaps");
    check(status("VmRSS") < resident + (std::uint64_t{8} << 20), "and so does the memory");

    Heap heap;
    grow(heap, std::uint64_t{10} << 20);
    rlimit before{};
    check_equal(::getrlimit(RLIMIT_AS, &before), 0, "getrlimit");
    auto tight = before;
    tight.rlim_cur = status("VmSize") + (std::uint64_t{1} << 20);
    check_equal(::setrlimit(RLIMIT_AS, &tight), 0, "setrlimit");
    bool refused = false;
    try {
        grow(heap, std::uint64_t{64} << 20);
    } catch (const std::bad_alloc&) {
        refused = true;
    }
    check_equal(::setrlimit(RLIMIT_AS, &before), 0, "setrlimit back");
    check(refused, "no memory for another group");
    check_equal(heap.check(), std::string{}, "the heap without memory");
    grow(heap, std::uint64_t{8} << 20);
    check_equal(heap.check(), std::string{}, "the heap that goes on");
}
#endif

// The end of a heap cannot report a failure, so it asks for no memory: not to
// keep the handle tables of more heaps than the pool holds, either. A heap
// that grows past its first page without memory says so.
NEURA_TEST(heap, a_heap_ends_without_asking_for_memory) {
    std::vector<std::unique_ptr<Heap>> heaps;
    for (int i = 0; i < 70; ++i) {
        auto& heap = *heaps.emplace_back(std::make_unique<Heap>());
        while (heap.last_handle() < 1'000) heap.create_object(0, 2);
    }
    {
        AllocationFault count;
        for (auto& heap : heaps) heap.reset();
        check_equal(count.allocations(), std::size_t{0}, "allocations at the end of 70 heaps");
    }
    std::size_t failures = 0;
    for (std::size_t nth = 1;; ++nth) {
        AllocationFault fault(nth);
        try {
            Heap heap;
            while (heap.last_handle() < 1'000) heap.create_object(0, 2);
        } catch (const std::bad_alloc&) {
            ++failures;
        }
        if (!fault.fired()) break;
    }
    check(failures > 0, "each failed allocation of a growing heap is reported");
    // Nor does freeing an entry report one: the pages it empties are only
    // kept for later.
    Heap emptied;
    while (emptied.last_handle() < 4'000) emptied.create_object(0, 2);
    {
        AllocationFault fault(1);
        for (std::uint64_t handle = 1; handle <= 4'000; ++handle) emptied.free(handle);
#ifndef NEURA_HEAP_ADDRESS_SANITIZER // Which keeps no pages.
        check(fault.fired(), "a list of emptied pages asks for memory");
#endif
    }
    check_equal(emptied.check(), std::string{}, "the heap after it");
    check(emptied.create_object(0, 2) == 4'001, "which goes on");
}

NEURA_TEST(heap, a_reset_forgets_the_pages_freed_before_it) {
    // A free that empties a page releases it, and the page list drops its
    // index only later. After a reset the same page is made again: it must
    // be listed once, in order, or a walk visits its entries twice.
    Heap heap;
    const auto baseline = heap.text_counters();
    const auto kept = heap.create_object(0, 1);
    const auto watermark = heap.watermark();
    const auto fill = [&] {
        while (heap.last_handle() < 1279) heap.create_object(0, 1);
    };
    fill();
    for (std::uint64_t handle = 256; handle < 512; ++handle) heap.free(handle);
    heap.reset_above(watermark, baseline);
    check_equal(heap.last_handle(), kept, "the last handle after the reset");
    check_equal(heap.next_live(kept), std::uint64_t{0}, "nothing above the baseline");
    fill();
    std::vector<std::uint64_t> visited, expected;
    heap.for_each_through(heap.last_handle(), [&](std::uint64_t handle, Heap::Ref) { visited.push_back(handle); });
    for (std::uint64_t handle = 1; handle < 1280; ++handle) expected.push_back(handle);
    check_equal(visited.size(), expected.size(), "entries visited");
    check(visited == expected, "each entry once, in handle order");
    check_equal(heap.check(), std::string(), "the heap is consistent");
}

NEURA_TEST(heap, a_reset_restores_partial_pages_with_mixed_entries) {
    const std::array<std::uint64_t, 3> values{1, 2, 3};
    for (const bool tracked : {false, true}) {
        for (const std::uint64_t keep : {0, 1, 254, 255, 256, 257, 511}) {
            Heap heap;
            if (tracked) heap.track_gc_writes();
            while (heap.last_handle() < keep) heap.create_text(EntryKind::Text, 3, "kept");
            const auto counters = heap.text_counters();
            const auto watermark = heap.watermark();
            for (int run = 0; run < 4; ++run) {
                for (int i = 0; i < 180; ++i) {
                    const auto list = heap.create_collection(EntryKind::List, 7, ElementWidth::W1, values);
                    heap.append(live(heap, list), 1024);
                    heap.create_text(EntryKind::Text, 3, "temporary");
                    heap.create_object(0, i % 5);
                    const auto array = heap.create_collection(EntryKind::Array, 9, ElementWidth::W1, values);
                    if (run == 3) heap.set_element(live(heap, array), 1, 256);
                    if (i % 7 == 0) heap.free(list);
                }
                heap.reset_above(watermark, counters);
                check_equal(heap.last_handle(), keep, "the original watermark");
                check_equal(heap.next_live(keep), std::uint64_t{0}, "no live temporaries");
                check_equal(heap.text_counters().allocations, keep, "the original text count");
                check_equal(heap.text_counters().bytes_copied, 4 * keep, "the original byte count");
                if (keep) check(heap.text(live(heap, keep)) == "kept", "the last permanent entry");
                check_equal(heap.check(), std::string(), "page counts after resetting across a boundary");
            }
            for (std::uint64_t h = 1; h <= keep; ++h) heap.mark_in_page(h, live(heap, h));
            for (int i = 0; i < 500; ++i) heap.create_object(1, 2);
            std::uint64_t dead = 0;
            heap.sweep_marked_pages(0, 0, [&](std::uint64_t cells) { dead += cells; });
            check_equal(dead, std::uint64_t{1500}, "only the new objects are dead");
            check_equal(heap.check(), std::string(), "page counts after collecting the next run");
        }
    }
}

NEURA_TEST(heap, a_reset_keeps_no_page_above_one_that_is_gone) {
    // The same with more pages than a reset keeps, so that it releases some
    // itself, with few and with most pages freed before (then free() has
    // dropped their indices already), and with pages reserved ahead.
    constexpr std::uint64_t page = 256;
    for (const bool ahead : {false, true}) {
        for (const std::uint64_t pages : {5, 17, 18, 40}) {
            for (const std::uint64_t freed : std::vector<std::uint64_t>{0, 1, 3, pages - 2}) {
                if (freed + 2 > pages) continue;
                const auto what = std::to_string(pages) + " pages, " + std::to_string(freed) + " freed, " + (ahead ? "ahead" : "none ahead");
                Heap heap;
                if (ahead) heap.prefetch_handle_pages(std::uint64_t{1} << 20);
                const auto baseline = heap.text_counters();
                heap.create_object(0, 1);
                const auto watermark = heap.watermark();
                const auto last = pages * page - 1;
                for (int run = 0; run < 3; ++run) {
                    while (heap.last_handle() < last) heap.create_object(0, 1);
                    check_equal(heap.check(), std::string(), what + ": consistent when filled");
                    std::uint64_t expected = 1, visited = 0;
                    heap.for_each_through(last, [&](std::uint64_t handle, Heap::Ref) {
                        check_equal(handle, expected++, what + ": each entry once, in order");
                        ++visited;
                    });
                    check_equal(visited, last, what + ": entries visited");
                    for (std::uint64_t handle = page; handle < (freed + 1) * page; ++handle) heap.free(handle);
                    heap.reset_above(watermark, baseline);
                    check_equal(heap.check(), std::string(), what + ": consistent after the reset");
                    // The first page and up to 16 empty ones stay, or the
                    // first alone when the run released a page itself.
                    const auto& table = *heap.handle_table();
                    const auto held = std::uint64_t(std::count_if(table.pages, table.pages + table.count, [](const auto* p) { return p != nullptr; }));
                    if (freed != 0) check_equal(held, std::uint64_t{1}, what + ": pages held after the reset");
                    else if (pages > 17) check_equal(held, std::uint64_t{17}, what + ": pages held after the reset");
                    else check(held >= pages && held <= pages + (ahead ? 17 : 0), what + ": pages held after the reset");
                }
            }
        }
    }
}

NEURA_TEST(heap, objects_track_each_field_and_its_flag) {
    Heap heap;
    const auto empty = live(heap, heap.create_object(2, 0));
    check_equal(heap.field_count(empty), std::size_t{0}, "no field");
    check(heap.leaf(empty), "an object without fields is a leaf");
    check_equal(heap.cells(empty), std::uint64_t{1}, "an empty object counts one cell");
    const auto ref = live(heap, heap.create_object(5, 3));
    check(heap.kind(ref) == EntryKind::Object, "kind");
    check_equal(heap.type(ref), std::uint32_t{5}, "layout");
    check(!heap.leaf(ref), "an object with fields is not a leaf");
    check_equal(heap.field_count(ref), std::size_t{3}, "field count");
    check_equal(heap.cells(ref), std::uint64_t{4}, "one cell per field and one for the object");
    check_equal(Heap::object_cells(3), std::uint64_t{4}, "object_cells");
    for (std::uint32_t f = 0; f < 3; ++f) check(!heap.initialized(ref, f), "a new field is uninitialized");
    heap.set_field(ref, 1, 0xffff'ffff'ffff'fff0ULL);
    check(heap.initialized(ref, 1) && !heap.initialized(ref, 0) && !heap.initialized(ref, 2), "only field 1 set");
    check_equal(heap.field(ref, 1), 0xffff'ffff'ffff'fff0ULL, "a field reads back its 64 bits");
    heap.set_field(ref, 2, 0);
    check(heap.initialized(ref, 2) && heap.field(ref, 2) == 0, "writing zero initializes");
    heap.restore_field(ref, 1, 9, false);
    check(!heap.initialized(ref, 1) && heap.field(ref, 1) == 9, "restore puts back value and flag");
    heap.restore_field(ref, 0, 4, true);
    check(heap.initialized(ref, 0) && heap.field(ref, 0) == 4, "restore can set the flag");
    check(heap.declared_width(ref) == ElementWidth::W8, "an object's declared width");
}

NEURA_TEST(heap, object_flags_cross_the_header_and_each_following_word) {
    Heap heap;
    for (const auto count : {0U, 1U, 8U, 9U, 15U, 16U, 17U, 79U, 80U, 81U, 144U, 145U}) {
        const auto object = live(heap, heap.create_object(7, count));
        auto builder = Heap::Builder::object(7, count);
        std::vector<std::uint64_t> values, expected, seen;
        std::vector<std::size_t> plan;
        for (unsigned i = 0; i < count; ++i) {
            check(!heap.initialized(object, i), "a preceding store did not set a neighbouring bit");
            const auto value = std::uint64_t{i} + 100;
            values.push_back(value);
            plan.push_back(i);
            heap.set_field(object, i, value);
            if (i % 3 == 1) {
                heap.restore_field(object, i, value, false);
            } else {
                builder.set_field(i, value);
                expected.push_back(value);
            }
        }
        const auto built = live(heap, heap.create(std::move(builder)));
        check(Heap::same(heap, object, heap, built), "incremental stores and the builder agree");
        heap.visit_fields(object, plan, [&](auto word) { seen.push_back(word); });
        check(seen == expected, "traversal skips uninitialized fields on both sides of a boundary");
        seen.clear();
        heap.visit_fields_reverse(built, plan, [&](auto word) { seen.push_back(word); });
        check(std::equal(seen.begin(), seen.end(), expected.rbegin(), expected.rend()), "reverse traversal");
        const auto full = live(heap, heap.create_object(7, values));
        seen.clear();
        heap.visit_fields(full, plan, [&](auto word) { seen.push_back(word); });
        check(seen == values, "traversal reaches the fields on both sides of a boundary");
        seen.clear();
        heap.visit_fields_reverse(full, plan, [&](auto word) { seen.push_back(word); });
        check(std::equal(seen.begin(), seen.end(), values.rbegin(), values.rend()), "and in reverse");
        for (unsigned i = 0; i < count; ++i) {
            check(heap.initialized(full, i) && heap.field(full, i) == values[i], "all fields initialized");
            heap.restore_field(object, i, values[i], true);
        }
        check(Heap::same(heap, object, heap, full), "restoring every flag reproduces a full object");
        check_equal(heap.cells(object), std::uint64_t{1} + count, "the logical charge includes every field");
    }
}

NEURA_TEST(heap, arrays_and_lists_hold_exact_bits) {
    Heap heap;
    const std::array<std::uint64_t, 3> values{0, 0x1'0000'0000ULL, std::numeric_limits<std::uint64_t>::max()};
    for (const auto kind : {EntryKind::Array, EntryKind::List}) {
        const auto ref = live(heap, heap.create_collection(kind, 9, ElementWidth::W2, values));
        check(heap.kind(ref) == kind && heap.type(ref) == 9, "kind and type");
        check(heap.declared_width(ref) == ElementWidth::W2, "declared width as passed");
        check(elements_of(heap, ref) == std::vector<std::uint64_t>(values.begin(), values.end()),
              "elements read back every bit, wider than the declared width included");
        heap.set_element(ref, 2, 7);
        check_equal(heap.element(ref, 2), std::uint64_t{7}, "set_element");
        check_equal(heap.element(ref, 1), std::uint64_t{0x1'0000'0000ULL}, "other elements unchanged");
        check_equal(heap.cells(ref), std::uint64_t{4}, "one cell per element");
        check_equal(heap.version(ref), std::uint64_t{0}, "a new collection's version");
    }
    const auto empty = live(heap, heap.create_collection(EntryKind::Array, 9, ElementWidth::W8, {}));
    check(heap.length(empty) == 0 && heap.leaf(empty) && heap.cells(empty) == 1, "an empty array");
    const auto filled = live(heap, heap.create_filled(EntryKind::List, 4, ElementWidth::W1, 5, 0x1ff));
    check(elements_of(heap, filled) == std::vector<std::uint64_t>(5, 0x1ff), "create_filled");
    check(heap.declared_width(filled) == ElementWidth::W1, "create_filled records the width");
    check_equal(Heap::collection_cells(5), std::uint64_t{6}, "collection_cells");
    check_equal(Heap::max_elements(), std::vector<std::uint64_t>().max_size(), "max_elements");
}

NEURA_TEST(heap, a_collection_of_bytes_is_the_collection_of_its_elements) {
    Heap heap;
    for (const std::size_t length : {0, 1, 7, 24, 25, 300, 70'000}) {
        std::string bytes(length, '\0');
        for (std::size_t i = 0; i < length; ++i) bytes[i] = static_cast<char>(i * 37 + 200);
        std::vector<std::uint64_t> elements;
        for (const char byte : bytes) elements.push_back(static_cast<unsigned char>(byte));
        for (const auto kind : {EntryKind::Array, EntryKind::List}) {
            const auto made = live(heap, heap.create_byte_collection(kind, 9, bytes));
            const auto same = live(heap, heap.create_collection(kind, 9, ElementWidth::W1, elements));
            check(heap.kind(made) == kind && heap.type(made) == 9, "kind and type");
            check(heap.declared_width(made) == heap.declared_width(same), "declared width");
            check(elements_of(heap, made) == elements_of(heap, same), "elements");
            check_equal(heap.cells(made), heap.cells(same), "cells");
            check_equal(heap.version(made), heap.version(same), "version");
            if (kind != EntryKind::List) continue;
            heap.append(made, 0x1ff);
            heap.append(same, 0x1ff);
            check(elements_of(heap, made) == elements_of(heap, same), "a list grows and widens as the other does");
        }
    }
    check(heap.check().empty(), "the heap is consistent");
}

NEURA_TEST(heap, lists_grow_shrink_and_count_versions) {
    Heap heap;
    const auto ref = live(heap, heap.create_collection(EntryKind::List, 1, ElementWidth::W8, {}));
    // Across the growth boundaries of the storage.
    std::vector<std::uint64_t> expected;
    for (std::uint64_t i = 0; i < 70; ++i) {
        heap.append(ref, i * 3);
        expected.push_back(i * 3);
        check_equal(heap.length(ref), expected.size(), "length after append");
        check_equal(heap.version(ref), i + 1, "every append increments the version");
    }
    check(elements_of(heap, ref) == expected, "appended elements in order");
    heap.remove(ref, 0);
    heap.remove(ref, 68);
    heap.remove(ref, 10);
    expected.erase(expected.begin());
    expected.erase(expected.begin() + 68);
    expected.erase(expected.begin() + 10);
    check(elements_of(heap, ref) == expected, "removal moves later elements down");
    check_equal(heap.version(ref), std::uint64_t{73}, "every removal increments the version");
    check_equal(heap.cells(ref), std::uint64_t{1 + 67}, "cells follow the length");
    heap.advance_version(ref);
    check_equal(heap.version(ref), std::uint64_t{74}, "advance_version");
    check(elements_of(heap, ref) == expected, "advance_version changes no element");
    const auto one = live(heap, heap.create_collection(EntryKind::List, 1, ElementWidth::W8, {}));
    heap.append(one, 5);
    heap.remove(one, 0);
    check(heap.length(one) == 0 && heap.version(one) == 2 && heap.leaf(one), "a list back to empty");
}

NEURA_TEST(heap, a_large_text_can_outlive_its_source_at_the_allocation_checkpoint) {
    Heap heap;
    std::string bytes(Heap::allocator_largest() + 1, 'x');
    bytes.front() = 'a';
    bytes.back() = 'z';
    const auto source = heap.create_text(EntryKind::Text, 3, bytes);
    const auto before = heap.text_counters();
    struct Refused {};
    try {
        heap.create_large_text(4, heap.text(live(heap, source)), [] { throw Refused{}; });
        check(false, "the checkpoint must be able to refuse the allocation");
    } catch (const Refused&) {
        check_equal(heap.last_handle(), source, "no handle consumed on failure");
        check_equal(heap.text_counters().allocations, before.allocations, "no text charged on failure");
        check_equal(heap.text_counters().bytes_copied, before.bytes_copied, "no bytes charged on failure");
    }

    const auto copy = heap.create_large_text(4, heap.text(live(heap, source)), [&] {
        check_equal(heap.last_handle(), source, "the pending copy has no handle");
        heap.sweep([](std::uint64_t, std::uint64_t) {});
        check(!heap.find(source), "the copy did not keep its source alive");
    });
    const auto item = live(heap, copy);
    check_equal(copy, source + 1, "one new handle");
    check(heap.kind(item) == EntryKind::Text && heap.type(item) == 4, "result kind and type");
    check_equal(heap.text(item), std::string_view(bytes), "all source bytes survived");
    check_equal(heap.text_counters().allocations, before.allocations + 1, "one text");
    check_equal(heap.text_counters().bytes_copied, before.bytes_copied + bytes.size(), "one copy");
    check(heap.check().empty(), "the heap is consistent");
}

NEURA_TEST(heap, text_and_bytes_are_bytes) {
    Heap heap;
    const std::string bytes("a\0\xff\x80z", 5);
    for (const auto kind : {EntryKind::Text, EntryKind::Bytes}) {
        const auto ref = live(heap, heap.create_text(kind, 6, bytes));
        check(heap.kind(ref) == kind, "kind");
        check_equal(std::string(heap.text(ref)), bytes, "text view");
        check_equal(heap.length(ref), std::size_t{5}, "length in bytes");
        check_equal(heap.element(ref, 2), std::uint64_t{0xff}, "a byte reads zero-extended");
        check_equal(heap.element(ref, 1), std::uint64_t{0}, "a zero byte");
        check_equal(heap.cells(ref), std::uint64_t{6}, "one cell per byte");
        check(heap.leaf(ref), "text holds no reference");
        check(heap.declared_width(ref) == ElementWidth::W1, "text is one byte wide");
        const auto view = heap.elements(ref);
        check(view.width == ElementWidth::W1 && view.length == 5 && std::memcmp(view.data, bytes.data(), 5) == 0,
              "elements() of text views its bytes");
        std::string out(5, '?');
        heap.copy_out(ref, out.data(), ElementWidth::W1);
        check_equal(out, bytes, "copy_out of text");
        const unsigned char in[2] = {1, 2};
        check_equal(heap.copy_in(ref, in, 2, ElementWidth::W1), std::size_t{0}, "copy_in leaves text alone");
        check_equal(std::string(heap.text(ref)), bytes, "text unchanged by copy_in");
    }
    const auto empty = live(heap, heap.create_text(EntryKind::Text, 6, ""));
    check(heap.text(empty).empty() && heap.cells(empty) == 1, "empty text counts one cell");
    check_equal(Heap::text_cells(5), std::uint64_t{6}, "text_cells");
}

NEURA_TEST(heap, bulk_copies_truncate_and_zero_extend) {
    Heap heap;
    const std::array<std::uint64_t, 3> values{0x0102'0304'0506'0708ULL, 0xffff'ffff'ffff'ffffULL, 0x80};
    const auto ref = live(heap, heap.create_collection(EntryKind::Array, 1, ElementWidth::W8, values));
    const auto view = heap.elements(ref);
    check(view.length == 3 && view.width == ElementWidth::W8, "view length and storage width");
    std::uint64_t first = 0;
    std::memcpy(&first, view.data, 8);
    check_equal(first, values[0], "the view holds the elements in place");
    for (const auto width : {ElementWidth::W1, ElementWidth::W2, ElementWidth::W4, ElementWidth::W8}) {
        const auto w = static_cast<std::size_t>(width);
        std::vector<unsigned char> out(3 * w + 1, 0xee);
        heap.copy_out(ref, out.data(), width);
        check_equal(static_cast<int>(out[3 * w]), 0xee, "copy_out writes length * width bytes");
        for (std::size_t i = 0; i < 3; ++i) {
            std::uint64_t got = 0;
            std::memcpy(&got, out.data() + i * w, w);
            const auto mask = w == 8 ? ~std::uint64_t{0} : (std::uint64_t{1} << (8 * w)) - 1;
            check_equal(got, values[i] & mask, "copy_out keeps the low bytes");
        }
    }
    // copy_in: zero-extends, stores min(length, count).
    const std::array<std::uint16_t, 2> narrow{0xfffe, 0x0001};
    check_equal(heap.copy_in(ref, narrow.data(), 2, ElementWidth::W2), std::size_t{2}, "copy_in count");
    check(elements_of(heap, ref) == std::vector<std::uint64_t>{0xfffe, 1, 0x80}, "copy_in zero-extends, keeps the rest");
    const std::array<std::uint32_t, 5> wide{0x8000'0001U, 2, 3, 4, 5};
    check_equal(heap.copy_in(ref, wide.data(), 5, ElementWidth::W4), std::size_t{3}, "copy_in stops at the length");
    check(elements_of(heap, ref) == std::vector<std::uint64_t>{0x8000'0001U, 2, 3}, "copy_in W4 zero-extends");
    const std::array<std::uint8_t, 1> byte{0x9c};
    check_equal(heap.copy_in(ref, byte.data(), 1, ElementWidth::W1), std::size_t{1}, "copy_in W1");
    check(elements_of(heap, ref) == std::vector<std::uint64_t>{0x9c, 2, 3}, "copy_in W1 element");
    const std::array<std::uint64_t, 1> full{0xdead'beef'0000'0001ULL};
    heap.copy_in(ref, full.data(), 1, ElementWidth::W8);
    check_equal(heap.element(ref, 0), full[0], "copy_in W8");
    const auto empty = live(heap, heap.create_collection(EntryKind::List, 1, ElementWidth::W8, {}));
    std::uint64_t untouched = 5;
    heap.copy_out(empty, &untouched, ElementWidth::W8);
    check_equal(untouched, std::uint64_t{5}, "copy_out of an empty list writes nothing");
    check_equal(heap.copy_in(empty, full.data(), 1, ElementWidth::W8), std::size_t{0}, "copy_in into an empty list");
}

NEURA_TEST(heap, identity_is_assigned_once_in_request_order) {
    Heap heap;
    const auto a = live(heap, heap.create_object(1, 0));
    const auto b = live(heap, heap.create_object(1, 0));
    check_equal(heap.identity(a), std::uint64_t{0}, "no identity before a request");
    check_equal(heap.last_identity(), std::uint64_t{0}, "no identity given yet");
    check_equal(heap.ensure_identity(b), std::uint64_t{1}, "first request");
    check_equal(heap.ensure_identity(a), std::uint64_t{2}, "second request");
    check_equal(heap.ensure_identity(b), std::uint64_t{1}, "a second request keeps the number");
    check_equal(heap.identity(a), std::uint64_t{2}, "identity reads the number");
    check_equal(heap.last_identity(), std::uint64_t{2}, "the last identity given");
}

NEURA_TEST(heap, traversal_visits_references_by_plan_and_flag) {
    Heap heap;
    const auto target = heap.create_object(1, 0);
    const auto freed = heap.create_object(1, 0);
    heap.free(freed);
    const auto object = live(heap, heap.create_object(2, 4));
    heap.set_field(object, 0, 0);       // nil
    heap.set_field(object, 1, target);  // live
    heap.set_field(object, 2, freed);   // freed
    heap.restore_field(object, 3, 99, false);  // uninitialized, but holds bits
    std::vector<std::uint64_t> seen;
    const std::array<std::size_t, 4> plan{0, 1, 2, 3};
    heap.visit_fields(object, plan, [&](std::uint64_t bits) { seen.push_back(bits); });
    check(seen == std::vector<std::uint64_t>{0, target, freed}, "initialized planned fields, in order");
    seen.clear();
    const std::array<std::size_t, 1> only{2};
    heap.visit_fields(object, only, [&](std::uint64_t bits) { seen.push_back(bits); });
    check(seen == std::vector<std::uint64_t>{freed}, "only planned fields");
    const std::array<std::uint64_t, 3> refs{target, 0, freed};
    const auto list = live(heap, heap.create_collection(EntryKind::List, 3, ElementWidth::W8, refs));
    seen.clear();
    heap.visit_elements(list, [&](std::uint64_t bits) { seen.push_back(bits); });
    check(seen == std::vector<std::uint64_t>(refs.begin(), refs.end()), "every element in order");

    auto builder = Heap::Builder::object(2, 3);
    builder.set_field(2, target);
    seen.clear();
    builder.visit_fields(std::span<const std::size_t>(plan.data(), 3), [&](std::uint64_t bits) { seen.push_back(bits); });
    check(seen == std::vector<std::uint64_t>{target}, "a builder visits its initialized fields");
    auto collection = Heap::Builder::collection(EntryKind::Array, 3, ElementWidth::W8);
    collection.push(target);
    collection.push(0);
    seen.clear();
    collection.visit_elements([&](std::uint64_t bits) { seen.push_back(bits); });
    check(seen == std::vector<std::uint64_t>{target, 0}, "a builder visits its elements");
    check(collection.references().size() == 2 && collection.references()[0] == target, "builder references");
}

NEURA_TEST(heap, a_failed_replacement_page_preserves_the_exact_cut) {
    Heap heap;
    heap.track_gc_writes();
    // One sparse sealed page and an unsealed page with no survivors.
    for (unsigned i = 0; i < 300; ++i) heap.create_object(1, 2);
    const auto kept = live(heap, 17);
    heap.mark_page(17);
    Heap::SweepBatch batch;
    AllocationFault fault(1);
    const auto cells = heap.sweep_pages(batch);
    const bool failed = fault.fired();
    fault.disarm();
    check(failed, "replacement allocation failed during the cut");
    check(cells == 299 * 3 && batch.handles() == 45 && batch.cells() == 45 * 3,
          "only the second page proceeded to the worker");
    check(heap.find(17) == kept && heap.next_live(0) == 17 && !heap.next_live(17),
          "the first page used its exact bitmap for inline sweep");
    check(heap.create_object(1, 2) == 301, "allocation continued at the old frontier");
    batch.sweep();
    batch.merge(heap);
    check(heap.check().empty(), "consistent heap after mixed fallback");
}

NEURA_TEST(heap, sweep_frees_unmarked_entries_in_handle_order) {
    Heap heap;
    std::vector<std::uint64_t> handles;
    handles.push_back(heap.create_object(1, 2));                                      // 3 cells
    handles.push_back(heap.create_text(EntryKind::Text, 2, "abcd"));                   // 5 cells
    handles.push_back(heap.create_filled(EntryKind::List, 3, ElementWidth::W8, 6, 0));  // 7 cells
    handles.push_back(heap.create_object(1, 0));                                      // 1 cell
    check(heap.mark(live(heap, handles[1])), "first mark");
    check(!heap.mark(live(heap, handles[1])), "second mark of the same entry");
    check(heap.mark(live(heap, handles[3])), "mark");
    check(heap.marked(live(heap, handles[1])) && !heap.marked(live(heap, handles[0])), "marked");
    std::vector<std::pair<std::uint64_t, std::uint64_t>> dropped;
    heap.sweep([&](std::uint64_t handle, std::uint64_t cells) { dropped.emplace_back(handle, cells); });
    check(dropped == std::vector<std::pair<std::uint64_t, std::uint64_t>>{{handles[0], 3}, {handles[2], 7}},
          "unmarked entries with their cells, in handle order");
    check(!heap.find(handles[0]) && !heap.find(handles[2]), "dropped entries are gone");
    check(!heap.marked(live(heap, handles[1])) && !heap.marked(live(heap, handles[3])), "survivors are unmarked");
    dropped.clear();
    heap.sweep([&](std::uint64_t handle, std::uint64_t cells) { dropped.emplace_back(handle, cells); });
    check(dropped.size() == 2, "a sweep without marks frees everything");
    check(!heap.find(handles[1]) && !heap.find(handles[3]) && heap.next_live(0) == 0, "heap empty");
}

NEURA_TEST(heap, builders_create_what_they_hold) {
    Heap heap;
    auto object = Heap::Builder::object(4, 2);
    check_equal(object.cells(), std::uint64_t{3}, "builder object cells");
    object.set_field(1, 77);
    const auto o = live(heap, heap.create(std::move(object)));
    check(heap.kind(o) == EntryKind::Object && heap.type(o) == 4, "object kind and layout");
    check(!heap.initialized(o, 0) && heap.initialized(o, 1) && heap.field(o, 1) == 77, "builder fields");

    auto list = Heap::Builder::collection(EntryKind::List, 8, ElementWidth::W1);
    list.reserve(4);
    list.push(300);
    const unsigned char raw[3] = {0, 0x80, 0xff};
    list.push_bytes(raw, 3);
    check_equal(list.length(), std::size_t{4}, "builder length");
    check_equal(list.cells(), std::uint64_t{5}, "builder list cells");
    const auto l = live(heap, heap.create(std::move(list)));
    check(elements_of(heap, l) == std::vector<std::uint64_t>{300, 0, 0x80, 0xff}, "builder elements");
    check(heap.declared_width(l) == ElementWidth::W1 && heap.version(l) == 0, "builder list width and version");

    auto text = Heap::Builder::text(EntryKind::Bytes, 5);
    text.reserve_bytes(8);
    text.append("ab");
    text.push_byte(0xff);
    text.append_elements(heap, l);
    check_equal(text.size(), std::size_t{7}, "builder text size");
    check_equal(std::string(text.bytes()), std::string("ab\xff\x2c\x00\x80\xff", 7), "elements append their low byte");
    check_equal(text.cells(), std::uint64_t{8}, "builder text cells");
    const auto t = live(heap, heap.create(std::move(text)));
    check(heap.kind(t) == EntryKind::Bytes && heap.type(t) == 5 && heap.text(t).size() == 7, "bytes entry");

    const std::array<std::uint64_t, 3> narrow_values{0, 0x80, 0xff};
    const auto narrow = live(heap, heap.create_collection(EntryKind::List, 8, ElementWidth::W1, narrow_values));
    const auto empty = live(heap, heap.create_collection(EntryKind::Array, 8, ElementWidth::W1, {}));
    auto narrow_text = Heap::Builder::text(EntryKind::Bytes, 5);
    narrow_text.append("x");
    narrow_text.append_elements(heap, empty);
    narrow_text.append_elements(heap, narrow);
    check_equal(std::string(narrow_text.bytes()), std::string("x\0\x80\xff", 4), "packed bytes append in order");
    check(heap.elements(narrow).width == ElementWidth::W1 && heap.version(narrow) == 0,
          "appending does not widen or mutate the source list");

    auto cleared = Heap::Builder::text(EntryKind::Text, 5);
    cleared.append("xyz");
    cleared.clear_bytes();
    check(cleared.bytes().empty() && cleared.cells() == 1, "clear_bytes");
    check(heap.text(live(heap, heap.create(std::move(cleared)))).empty(), "an emptied text");
}

// Every element of a filled collection is the value, also in a block that
// held other data: zero, and one whose bytes differ, at every width.
NEURA_TEST(heap, a_filled_collection_holds_its_value_in_a_used_block) {
    for (const auto kind : {EntryKind::Array, EntryKind::List}) {
        for (const auto width : {ElementWidth::W1, ElementWidth::W2, ElementWidth::W4, ElementWidth::W8}) {
            const auto ones = ~std::uint64_t{0} >> (64 - 8 * static_cast<unsigned>(width));
            for (const std::size_t length : {0, 1, 3, 8, 31, 600}) {
                const auto what = "width " + std::to_string(static_cast<int>(width)) + ", length " + std::to_string(length);
                for (const std::uint64_t value : {std::uint64_t{0}, 0x0102030405060708 & ones, ones + 1}) {
                    Heap heap;
                    const auto before = heap.create_filled(kind, 2, width, length, ones);
                    const auto dirty = elements_of(heap, live(heap, before));
                    check(dirty == std::vector<std::uint64_t>(length, ones), what + ": all bits");
                    heap.free(before);
                    const auto filled = live(heap, heap.create_filled(kind, 2, width, length, value));
                    check(elements_of(heap, filled) == std::vector<std::uint64_t>(length, value), what + ": value "
                        + std::to_string(value));
                    check_equal(heap.cells(filled), length + 1, what + ": cells");
                    check_equal(heap.check(), std::string(), what + ": consistent");
                }
            }
        }
    }
}

// A builder writes a large text into the block of its entry and a short one
// beside the heap: around the change, both hold the same bytes and count the
// same, and creating the large one copies nothing.
NEURA_TEST(heap, a_built_text_of_every_size_is_its_elements) {
    for (const std::size_t length : {std::size_t{0}, std::size_t{1}, std::size_t{2000}, std::size_t{2023},
                                     std::size_t{2024}, std::size_t{2025}, std::size_t{2047}, std::size_t{2048},
                                     std::size_t{2049}, std::size_t{70000}, std::size_t{5000000}}) {
        const auto label = std::to_string(length) + " bytes: ";
        std::string expected(length, 0);
        for (std::size_t i = 0; i < length; ++i) expected[i] = static_cast<char>(i * 131 + (i >> 8));
        for (const auto width : {ElementWidth::W1, ElementWidth::W8}) {
            Heap heap;
            std::vector<std::uint64_t> values(expected.size());
            for (std::size_t i = 0; i < length; ++i) values[i] = static_cast<unsigned char>(expected[i]);
            if (width == ElementWidth::W8 && length != 0) values[0] |= 0x100; // An element wider than a byte.
            const auto source = heap.create_collection(EntryKind::List, 8, ElementWidth::W1, values);
            auto text = Heap::Builder::text_of_elements(EntryKind::Bytes, 5, heap, heap.find(source));
            check(text.bytes() == expected, label + "what the builder holds");
            check_equal(text.size(), length, label + "its size");
            check_equal(text.cells(), std::uint64_t{1} + length, label + "its cells");
            // The source need not live until the text is made.
            const auto old = live(heap, source);
            while (heap.length(old) != 0) heap.remove(old, heap.length(old) - 1);
            const auto* made = text.bytes().data();
            const auto before = heap.text_counters();
            const auto t = live(heap, heap.create(std::move(text)));
            check(heap.kind(t) == EntryKind::Bytes && heap.type(t) == 5 && heap.text(t) == expected, label + "the entry");
            check_equal(heap.cells(t), std::uint64_t{1} + length, label + "the entry's cells");
            check_equal(heap.text_counters().allocations - before.allocations, std::uint64_t{1}, label + "texts made");
            check_equal(heap.text_counters().bytes_copied - before.bytes_copied, std::uint64_t{length}, label + "bytes");
            if (width == ElementWidth::W1 && length > 4096) check(heap.text(t).data() == made, label + "made in place");

            auto cleared = Heap::Builder::text_of_elements(EntryKind::Text, 5, heap, t);
            cleared.clear_bytes();
            check(cleared.bytes().empty() && cleared.cells() == 1, label + "cleared");
            check(heap.text(live(heap, heap.create(std::move(cleared)))).empty(), label + "an emptied text");
            // One that never becomes an entry frees its block.
            (void)Heap::Builder::text_of_elements(EntryKind::Text, 5, heap, t);
        }
    }
}

// A large text built in the block of its entry, with every allocation from
// the block to the handle refused once: no half-made entry is in the heap,
// nothing is counted for it, and the next one is made as before.
NEURA_TEST(heap, a_refused_allocation_leaves_no_half_made_text) {
    constexpr std::size_t length = 5000;
    constexpr std::size_t texts = 1500; // The handles take new pages on the way.
    bool after_first = false;
    // Round 0 refuses nothing and makes what the thread keeps for its heaps.
    for (std::size_t nth = 0; nth < 10000; ++nth) {
        Heap heap;
        const auto source = heap.create_filled(EntryKind::List, 8, ElementWidth::W1, length, 'x');
        const auto from = heap.find(source);
        const auto before = heap.text_counters();
        std::size_t made = 0;
        std::size_t refused = 0;
        AllocationFault fault(nth);
        for (std::size_t i = 0; i < texts; ++i) {
            try {
                heap.create(Heap::Builder::text_of_elements(EntryKind::Text, 5, heap, from));
                ++made;
            } catch (const std::bad_alloc&) {
                ++refused;
                if (made != 0) after_first = true;
            }
        }
        const bool fired = fault.fired();
        fault.disarm();
        const auto label = "allocation " + std::to_string(nth) + ": ";
        check_equal(refused, static_cast<std::size_t>(fired ? 1 : 0), label + "one refusal");
        std::size_t found = 0;
        heap.for_each([&](std::uint64_t, Heap::Ref item) {
            ++found;
            check(heap.length(item) == length && heap.cells(item) == 1 + length, label + "a whole entry");
        });
        check_equal(found, made + 1, label + "the heap has the texts it made and their source");
        check_equal(heap.text_counters().allocations - before.allocations, std::uint64_t{made}, label + "texts counted");
        check_equal(heap.text_counters().bytes_copied - before.bytes_copied, std::uint64_t{made * length},
                    label + "bytes counted");
        check(heap.check().empty(), label + "consistent: " + heap.check());
        if (nth != 0 && !fired) break;
    }
    check(after_first, "an allocation after the first text was refused");
}

NEURA_TEST(heap, same_compares_everything_but_marks) {
    Heap a;
    Heap b;
    const auto make = [](Heap& heap) {
        const auto o = heap.create_object(3, 2);
        heap.set_field(heap.find(o), 0, 5);
        const std::array<std::uint64_t, 2> values{1, 2};
        const auto l = heap.create_collection(EntryKind::List, 4, ElementWidth::W8, values);
        const auto t = heap.create_text(EntryKind::Text, 5, "hi");
        return std::array<std::uint64_t, 3>{o, l, t};
    };
    const auto x = make(a);
    const auto y = make(b);
    for (std::size_t i = 0; i < 3; ++i) check(Heap::same(a, a.find(x[i]), b, b.find(y[i])), "equal entries");
    // An uninitialized field's bits do not count.
    b.restore_field(b.find(y[0]), 1, 9, false);
    check(Heap::same(a, a.find(x[0]), b, b.find(y[0])), "uninitialized bits are ignored");
    b.restore_field(b.find(y[0]), 1, 0, true);
    check(!Heap::same(a, a.find(x[0]), b, b.find(y[0])), "a field's flag counts");
    b.restore_field(b.find(y[0]), 1, 0, false);
    b.set_field(b.find(y[0]), 0, 6);
    check(!Heap::same(a, a.find(x[0]), b, b.find(y[0])), "a field's bits count");
    b.set_field(b.find(y[0]), 0, 5);
    b.mark(b.find(y[0]));
    check(Heap::same(a, a.find(x[0]), b, b.find(y[0])), "marks do not count");
    b.advance_version(b.find(y[1]));
    check(!Heap::same(a, a.find(x[1]), b, b.find(y[1])), "the version counts");
    a.advance_version(a.find(x[1]));
    a.set_element(a.find(x[1]), 1, 3);
    check(!Heap::same(a, a.find(x[1]), b, b.find(y[1])), "elements count");
    b.ensure_identity(b.find(y[0]));
    check(!Heap::same(a, a.find(x[0]), b, b.find(y[0])), "identity counts");
    check(!Heap::same(a, a.find(x[2]), b, b.find(y[1])), "kind counts");
    const auto other = b.create_text(EntryKind::Text, 5, "ho");
    check(!Heap::same(a, a.find(x[2]), b, b.find(other)), "bytes count");
    const auto typed = b.create_text(EntryKind::Text, 6, "hi");
    check(!Heap::same(a, a.find(x[2]), b, b.find(typed)), "type counts");
}

NEURA_TEST(heap, element_widths_follow_the_element_type) {
    using Kind = nvr::TypeKind;
    check(nvm::element_width({Kind::Bool}) == ElementWidth::W1, "bool");
    check(nvm::element_width({Kind::Unsigned, 8}) == ElementWidth::W1, "uint8");
    check(nvm::element_width({Kind::Signed, 16}) == ElementWidth::W2, "int16");
    check(nvm::element_width({Kind::BFloat, 16}) == ElementWidth::W2, "bfloat16");
    check(nvm::element_width({Kind::Float, 32}) == ElementWidth::W4, "float32");
    check(nvm::element_width({Kind::Signed, 32}) == ElementWidth::W4, "int32");
    check(nvm::element_width({Kind::Unsigned, 64}) == ElementWidth::W8, "uint64");
    check(nvm::element_width({Kind::Float, 64}) == ElementWidth::W8, "float64");
    check(nvm::element_width({Kind::Text}) == ElementWidth::W8, "text reference");
    check(nvm::element_width({Kind::Object, 0, 1}) == ElementWidth::W8, "object reference");
    check(nvm::element_width({Kind::List, 0, 1}) == ElementWidth::W8, "list reference");
}

// --- Storage: elements at their declared width, widening, block reuse ------

namespace {

constexpr std::array<ElementWidth, 4> all_widths{ElementWidth::W1, ElementWidth::W2, ElementWidth::W4,
                                                 ElementWidth::W8};
constexpr std::array<ElementWidth, 3> narrow_widths{ElementWidth::W1, ElementWidth::W2, ElementWidth::W4};

std::size_t bytes_of(ElementWidth width) { return static_cast<std::size_t>(width); }

std::uint64_t mask_of(ElementWidth width) {
    return width == ElementWidth::W8 ? ~std::uint64_t{0} : (std::uint64_t{1} << (8 * bytes_of(width))) - 1;
}

std::string label(EntryKind kind, ElementWidth width, std::size_t length = 0) {
    return std::string(kind == EntryKind::List ? "list" : "array") + " W" + std::to_string(bytes_of(width)) +
           " length " + std::to_string(length);
}

// `count` values that fit `width`, with every bit of the width used somewhere
// (the top bit included) and the largest value at the ends.
std::vector<std::uint64_t> narrow_values(std::size_t count, ElementWidth width, std::uint64_t seed = 1) {
    std::vector<std::uint64_t> out;
    for (std::size_t i = 0; i < count; ++i) {
        out.push_back(((i + seed) * 0x9e37'79b9'7f4a'7c15ULL ^ (i << 7)) & mask_of(width));
    }
    if (count != 0) out.front() = mask_of(width);
    if (count > 1) out.back() = mask_of(width) ^ 1;
    return out;
}

// The values as `width`-byte elements in host byte order, low bytes kept.
std::vector<unsigned char> packed(const std::vector<std::uint64_t>& values, ElementWidth width) {
    std::vector<unsigned char> out(values.size() * bytes_of(width));
    for (std::size_t i = 0; i < values.size(); ++i) {
        const auto v = values[i];
        unsigned char* at = out.data() + i * bytes_of(width);
        switch (width) {
        case ElementWidth::W1: { const auto x = static_cast<std::uint8_t>(v); std::memcpy(at, &x, 1); break; }
        case ElementWidth::W2: { const auto x = static_cast<std::uint16_t>(v); std::memcpy(at, &x, 2); break; }
        case ElementWidth::W4: { const auto x = static_cast<std::uint32_t>(v); std::memcpy(at, &x, 4); break; }
        case ElementWidth::W8: std::memcpy(at, &v, 8); break;
        }
    }
    return out;
}

std::vector<std::uint64_t> masked(std::vector<std::uint64_t> values, ElementWidth width) {
    for (auto& v : values) v &= mask_of(width);
    return values;
}

// The view's bytes and width, checked against the values stored at `width`.
void check_view(const Heap& heap, Heap::Ref ref, const std::vector<std::uint64_t>& values, ElementWidth width,
                const std::string& what) {
    const auto view = heap.elements(ref);
    check(view.width == width, what + ": view width");
    check_equal(view.length, values.size(), what + ": view length");
    const auto expected = packed(values, width);
    check(expected.empty() || std::memcmp(view.data, expected.data(), expected.size()) == 0,
          what + ": the view holds the elements in host byte order at the storage width");
}

// Lengths around the block-size boundaries of an array of `width` (a 24-byte
// header and the elements) and of a list's buffer, and the first lengths.
std::vector<std::size_t> boundary_lengths(ElementWidth width) {
    std::vector<std::size_t> lengths{0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33};
    const auto w = bytes_of(width);
    for (const std::size_t block : {32, 64, 128, 136, 256, 272, 512, 1024, 2048, 2056, 65536}) {
        for (const auto n : {block / w, block >= 24 ? (block - 24) / w : 0}) {
            for (const auto m : {n == 0 ? n : n - 1, n, n + 1}) {
                if (std::find(lengths.begin(), lengths.end(), m) == lengths.end()) lengths.push_back(m);
            }
        }
    }
    std::sort(lengths.begin(), lengths.end());
    return lengths;
}

// A value with one bit above `width`.
std::uint64_t one_above(ElementWidth width) { return std::uint64_t{1} << (8 * bytes_of(width)); }

} // namespace

NEURA_TEST(heap, collections_hold_every_width_at_boundary_lengths) {
    for (const auto kind : {EntryKind::Array, EntryKind::List}) {
        for (const auto width : all_widths) {
            Heap heap;
            Heap wide;
            for (const auto length : boundary_lengths(width)) {
                const auto what = label(kind, width, length);
                const auto values = narrow_values(length, width);
                const auto handle = heap.create_collection(kind, 9, width, values);
                const auto ref = live(heap, handle);
                check(heap.kind(ref) == kind && heap.type(ref) == 9, what + ": kind and type");
                check(heap.declared_width(ref) == width, what + ": declared width");
                check_equal(heap.length(ref), length, what + ": length");
                check_equal(heap.cells(ref), std::uint64_t{length + 1}, what + ": one cell per element");
                check_equal(heap.leaf(ref), length == 0, what + ": leaf");
                check(elements_of(heap, ref) == values, what + ": elements");
                check_view(heap, ref, values, width, what);
                std::vector<std::uint64_t> visited;
                heap.visit_elements(ref, [&](std::uint64_t bits) { visited.push_back(bits); });
                check(visited == values, what + ": visit_elements");
                for (const auto out_width : all_widths) {
                    std::vector<unsigned char> out(length * bytes_of(out_width) + 1, 0xee);
                    heap.copy_out(ref, out.data(), out_width);
                    check_equal(static_cast<int>(out.back()), 0xee, what + ": copy_out stops at the end");
                    out.pop_back();
                    check(out == packed(masked(values, out_width), out_width),
                          what + ": copy_out at W" + std::to_string(bytes_of(out_width)));
                }
                // An equal collection stored at eight bytes, in another heap.
                const auto other = live(wide, wide.create_collection(kind, 9, ElementWidth::W8, values));
                check(Heap::same(heap, ref, wide, other), what + ": same() across storage widths");
                // The builder makes the same entry.
                auto builder = Heap::Builder::collection(kind, 9, width);
                for (const auto v : values) builder.push(v);
                const auto built = live(heap, heap.create(std::move(builder)));
                check(Heap::same(heap, ref, heap, built) && heap.declared_width(built) == width, what + ": builder");
                check_view(heap, built, values, width, what + " (built)");
                if (length == 0) continue;
                // Writers that keep the width.
                const auto replacement = narrow_values(length, width, 7);
                const auto in = packed(replacement, width);
                check_equal(heap.copy_in(ref, in.data(), length, width), length, what + ": copy_in count");
                check(elements_of(heap, ref) == replacement, what + ": copy_in at the storage width");
                const auto bytes = packed(masked(values, ElementWidth::W1), ElementWidth::W1);
                heap.copy_in(ref, bytes.data(), length, ElementWidth::W1);
                check(elements_of(heap, ref) == masked(values, ElementWidth::W1), what + ": copy_in zero-extends");
                heap.set_element(ref, 0, 0);
                heap.set_element(ref, length - 1, mask_of(width));
                check(heap.element(ref, length - 1) == mask_of(width) && (length == 1 || heap.element(ref, 0) == 0),
                      what + ": set_element");
                check(heap.elements(ref).width == width, what + ": narrow writes keep the storage width");
                check(heap.find(handle) == ref, what + ": the Ref still names the entry");
                const auto filled = live(heap, heap.create_filled(kind, 9, width, length, mask_of(width)));
                check(elements_of(heap, filled) == std::vector<std::uint64_t>(length, mask_of(width)), what + ": create_filled");
                check(heap.elements(filled).width == width && heap.cells(filled) == length + 1, what + ": create_filled width");
            }
        }
    }
}

NEURA_TEST(heap, lists_grow_and_shrink_at_every_width) {
    for (const auto width : all_widths) {
        Heap heap;
        const auto handle = heap.create_collection(EntryKind::List, 3, width, {});
        const auto ref = live(heap, handle);
        // Across every growth step of the buffer up to 600 elements.
        const auto values = narrow_values(600, width);
        std::vector<std::uint64_t> expected;
        for (std::size_t i = 0; i < values.size(); ++i) {
            heap.append(ref, values[i]);
            expected.push_back(values[i]);
            check_equal(heap.length(ref), expected.size(), label(EntryKind::List, width, i) + ": length");
            check_equal(heap.element(ref, i), values[i], label(EntryKind::List, width, i) + ": appended element");
            check_equal(heap.element(ref, 0), values[0], label(EntryKind::List, width, i) + ": first element kept");
            if ((i & (i + 1)) == 0 || i % 37 == 0) check(elements_of(heap, ref) == expected, label(EntryKind::List, width, i));
        }
        check(heap.find(handle) == ref, "growth keeps the Ref");
        check_view(heap, ref, expected, width, label(EntryKind::List, width, 600));
        check_equal(heap.version(ref), std::uint64_t{600}, "versions");
        for (const std::size_t index : {std::size_t{599}, std::size_t{0}, std::size_t{300}, std::size_t{1}, std::size_t{594}}) {
            heap.remove(ref, index);
            expected.erase(expected.begin() + static_cast<std::ptrdiff_t>(index));
            check(elements_of(heap, ref) == expected, label(EntryKind::List, width) + ": remove " + std::to_string(index));
        }
        while (heap.length(ref) != 0) heap.remove(ref, heap.length(ref) - 1);
        check(heap.leaf(ref) && heap.cells(ref) == 1 && heap.version(ref) == 600 + 4 + 596, "emptied list");
        heap.append(ref, values[3]);
        check(elements_of(heap, ref) == std::vector<std::uint64_t>{values[3]}, "append after emptying");
        // A list created with elements grows from there.
        const auto made = live(heap, heap.create_collection(EntryKind::List, 3, width, narrow_values(5, width)));
        auto more = narrow_values(5, width);
        for (std::size_t i = 0; i < 40; ++i) {
            heap.append(made, values[i]);
            more.push_back(values[i]);
        }
        check(elements_of(heap, made) == more, label(EntryKind::List, width) + ": growth of a created list");
        const auto repeated = live(heap, heap.create_filled(EntryKind::List, 3, width, 3, 1));
        heap.append(repeated, 2);
        check(elements_of(heap, repeated) == std::vector<std::uint64_t>{1, 1, 1, 2}, "growth of a filled list");
    }
}

NEURA_TEST(heap, objects_keep_initialized_bits_across_words) {
    for (const std::size_t count : {0, 1, 63, 64, 65, 127, 128, 129, 200}) {
        const auto what = "object of " + std::to_string(count) + " fields";
        Heap heap;
        const auto ref = live(heap, heap.create_object(4, count));
        check_equal(heap.field_count(ref), count, what + ": field count");
        check_equal(heap.cells(ref), std::uint64_t{count + 1}, what + ": cells");
        check_equal(heap.leaf(ref), count == 0, what + ": leaf");
        for (std::uint32_t f = 0; f < count; ++f) {
            check(!heap.initialized(ref, f) && heap.field(ref, f) == 0, what + ": a new field is uninitialized and zero");
        }
        // Every third field, and both sides of each word boundary.
        const auto chosen = [](std::uint32_t f) { return f % 3 == 0 || f % 64 == 63 || f % 64 == 0; };
        auto builder = Heap::Builder::object(4, count);
        std::vector<std::size_t> plan;
        std::vector<std::uint64_t> expected;
        for (std::uint32_t f = 0; f < count; ++f) {
            plan.push_back(f);
            const auto bits = (std::uint64_t{f} << 56) | 0x00ff'0000'0000'0001ULL | f;
            if (!chosen(f)) continue;
            heap.set_field(ref, f, bits);
            builder.set_field(f, bits);
            expected.push_back(bits);
        }
        for (std::uint32_t f = 0; f < count; ++f) {
            check_equal(heap.initialized(ref, f), chosen(f), what + ": flag of field " + std::to_string(f));
            if (chosen(f)) check_equal(heap.field(ref, f), (std::uint64_t{f} << 56) | 0x00ff'0000'0000'0001ULL | f, what + ": field bits");
        }
        std::vector<std::uint64_t> visited;
        heap.visit_fields(ref, plan, [&](std::uint64_t bits) { visited.push_back(bits); });
        check(visited == expected, what + ": visit_fields");
        const auto built = live(heap, heap.create(std::move(builder)));
        check(Heap::same(heap, ref, heap, built), what + ": the builder makes the same object");
        if (count == 0) continue;
        const auto last = static_cast<std::uint32_t>(count - 1);
        heap.restore_field(built, last, 5, !chosen(last));
        check(!Heap::same(heap, ref, heap, built), what + ": the last field's flag counts");
        heap.restore_field(built, last, heap.field(ref, last), chosen(last));
        check(Heap::same(heap, ref, heap, built), what + ": restored");
        for (std::uint32_t f = 0; f < count; ++f) heap.restore_field(ref, f, 0, false);
        for (std::uint32_t f = 0; f < count; ++f) check(!heap.initialized(ref, f), what + ": restore clears every flag");
        visited.clear();
        heap.visit_fields(ref, plan, [&](std::uint64_t bits) { visited.push_back(bits); });
        check(visited.empty(), what + ": nothing initialized to visit");
    }
}

// A run whose room was made for it at the start can be appended in parts: the
// list is the one that a run in one piece leaves, its capacity included.
NEURA_TEST(heap, a_reserved_run_in_parts_leaves_the_list_that_one_in_one_piece_leaves) {
    std::size_t widened = 0;
    for (const auto width : {ElementWidth::W1, ElementWidth::W2, ElementWidth::W4, ElementWidth::W8}) {
        for (const auto value : {std::uint64_t{7}, width == ElementWidth::W8 ? ~std::uint64_t{0} : one_above(width)}) {
            for (const std::size_t held : {0, 5, 100}) {
                for (const std::size_t count : {2, 9, 70, 1'001, 7'001}) {
                    const auto after = [&](const std::vector<std::size_t>& parts) {
                        Heap heap;
                        const auto ref = live(heap, heap.create_collection(EntryKind::List, 2, width, std::vector<std::uint64_t>(held, 3)));
                        const std::array<std::uint64_t, 1> words{value};
                        if (parts.size() > 1) heap.reserve_run(ref, words, count);
                        for (const auto part : parts) heap.append_repeated(ref, words, part);
                        widened += width == ElementWidth::W1 && !heap.bytes_are_packed(ref) ? 1 : 0;
                        return heap.snapshot();
                    };
                    check(after({count}) == after({1, count / 2, count - 1 - count / 2}),
                          label(EntryKind::List, width) + " of " + std::to_string(held) + " and " + std::to_string(count) + " times " +
                              std::to_string(value));
                }
            }
        }
    }
    check(widened != 0, "some lists are widened");
}

// The entry of a live handle, as machine code has it: also where the heap has
// no flat handle table.
void* live_entry(const Heap& heap, std::uint64_t handle) {
    const auto ref = live(heap, handle);
    void* entry = nullptr;
    static_assert(sizeof ref == sizeof entry && std::is_trivially_copyable_v<Heap::Ref>);
    std::memcpy(&entry, &ref, sizeof entry);
    return entry;
}

// Whether the entry of a live handle carries the flag of an old one.
bool is_old(Heap& heap, std::uint64_t handle) {
    const auto* flags = static_cast<const std::uint8_t*>(live_entry(heap, handle)) + Heap::flags_offset();
    return (*flags & Heap::old_gen_flag_mask()) != 0;
}

// Machine code grows a list by try_grow_list_entry where it can. The list, the
// blocks handed out and the free ones are then those the growth of append()
// leaves, and a refusal changes nothing. Without native allocation, as under
// AddressSanitizer, it always refuses. A concurrent mark that has copied the
// list before (which clears its flag) finds it written to after a growth alone.
NEURA_TEST(heap, a_list_grown_into_a_block_at_hand_is_the_one_append_grows) {
    const auto capacity_of = [](Heap& heap, std::uint64_t handle) {
        std::uint64_t capacity = 0;
        std::memcpy(&capacity, static_cast<const unsigned char*>(live_entry(heap, handle)) + Heap::list_capacity_offset(), sizeof capacity);
        return static_cast<std::size_t>(capacity);
    };
    // The last: a list of bytes that an element has widened to eight.
    for (const auto& [width, w] : {std::pair{ElementWidth::W1, std::size_t{1}}, std::pair{ElementWidth::W2, std::size_t{2}},
                                   std::pair{ElementWidth::W4, std::size_t{4}}, std::pair{ElementWidth::W8, std::size_t{8}},
                                   std::pair{ElementWidth::W1, std::size_t{8}}}) {
        const bool widened = static_cast<std::size_t>(width) != w;
        // One that is full, one with free elements, and none at all.
        for (const std::size_t held : {0, 1, 3, 4, 8, 16, 31, 64, 100, 128, 256, 500, 1024, 2048, 5000}) {
            if (widened && held == 0) continue;
            for (const bool freed : {false, true}) {
                std::array<Heap, 2> heaps;
                std::array<std::uint64_t, 2> lists{};
                auto values = narrow_values(held, width);
                if (widened) values.back() = one_above(width);
                for (std::size_t k = 0; k < 2; ++k) {
                    auto& heap = heaps[k];
                    heap.prepare_native_handles();
                    heap.track_gc_writes();
                    // A block of every class has been handed out, so
                    // each has a chunk, and with `freed` a free block.
                    std::vector<std::uint64_t> used;
                    for (std::size_t bytes = 8; bytes <= 2048; bytes += 8)
                        used.push_back(heap.create_filled(EntryKind::List, 1, ElementWidth::W1, bytes, 1));
                    lists[k] = heap.create_collection(EntryKind::List, 2, width, values);
                    if (freed) for (const auto handle : used) heap.free(handle);
                    heap.flag_old_through(lists[k]);
                    heap.clear_gc_dirty(live(heap, lists[k]));
                }
                const auto what = label(EntryKind::List, width) + (widened ? " widened, of " : " of ") + std::to_string(held) +
                                  (freed ? ", freed blocks" : "");
                const auto before = heaps[0].snapshot();
                check(before == heaps[1].snapshot(), what + ": equal at first");
                const auto capacity = capacity_of(heaps[0], lists[0]);
                const bool grown = heaps[0].try_grow_list_entry(live_entry(heaps[0], lists[0]));
                const auto next = std::max(2 * capacity, Heap::initial_list_capacity(w));
                check(grown == (Heap::native_allocation() && next * w <= 2048), what + ": when it grows");
                if (!grown) {
                    check(heaps[0].snapshot() == before && is_old(heaps[0], lists[0]) && !heaps[0].old_gen_dirty() &&
                              !heaps[0].gc_dirty(live(heaps[0], lists[0])),
                          what + ": a refusal changes nothing");
                    continue;
                }
                check(!is_old(heaps[0], lists[0]) && heaps[0].old_gen_dirty() && heaps[0].gc_dirty(live(heaps[0], lists[0])),
                      what + ": the write is noted");
                heaps[1].grow_list_entry(live_entry(heaps[1], lists[1]));
                check(heaps[0].snapshot() == heaps[1].snapshot(), what + ": the heap that growth leaves");
                check(elements_of(heaps[0], live(heaps[0], lists[0])) == values, what + ": the elements");
                check(heaps[0].check().empty(), what + ": " + heaps[0].check());
            }
        }
        // No block at hand: the class of the new buffer has no chunk yet.
        Heap heap;
        heap.prepare_native_handles();
        heap.track_gc_writes();
        const auto list = heap.create_collection(EntryKind::List, 2, width, {});
        heap.flag_old_through(list);
        heap.clear_gc_dirty(live(heap, list));
        const auto before = heap.snapshot();
        check(!heap.try_grow_list_entry(live_entry(heap, list)), "no block at hand");
        check(heap.snapshot() == before && is_old(heap, list) && !heap.gc_dirty(live(heap, list)), "nothing is changed");
    }
}

NEURA_TEST(heap, a_value_wider_than_the_storage_widens_the_collection) {
    // Each narrow width, each writer, with one bit above the width and with
    // every bit set. A Boolean collection is a W1 collection to the heap.
    enum class Writer { SetElement, Append, CopyIn8, CopyInWider, Collection, Filled, Builder };
    for (const auto width : narrow_widths) {
        for (const auto wide : {one_above(width), ~std::uint64_t{0}}) {
            for (const auto writer : {Writer::SetElement, Writer::Append, Writer::CopyIn8, Writer::CopyInWider,
                                      Writer::Collection, Writer::Filled, Writer::Builder}) {
                for (const auto kind : {EntryKind::Array, EntryKind::List}) {
                    if (writer == Writer::Append && kind != EntryKind::List) continue;
                    if (writer == Writer::CopyInWider && wide == ~std::uint64_t{0}) continue;
                    const auto what = label(kind, width) + " writer " + std::to_string(static_cast<int>(writer)) +
                                      " value " + std::to_string(wide);
                    Heap heap;
                    auto expected = narrow_values(5, width);
                    std::uint64_t handle = 0;
                    switch (writer) {
                    case Writer::Collection:
                        expected[2] = wide;
                        handle = heap.create_collection(kind, 2, width, expected);
                        break;
                    case Writer::Filled:
                        expected.assign(5, wide);
                        handle = heap.create_filled(kind, 2, width, 5, wide);
                        break;
                    case Writer::Builder: {
                        expected[4] = wide;
                        auto builder = Heap::Builder::collection(kind, 2, width);
                        for (const auto v : expected) builder.push(v);
                        handle = heap.create(std::move(builder));
                        break;
                    }
                    default:
                        handle = heap.create_collection(kind, 2, width, expected);
                        break;
                    }
                    const auto ref = live(heap, handle);
                    const auto before = heap.cells(ref);
                    if (writer == Writer::SetElement || writer == Writer::Append || writer == Writer::CopyIn8 ||
                        writer == Writer::CopyInWider) {
                        check_view(heap, ref, expected, width, what + ": before");
                    }
                    switch (writer) {
                    case Writer::SetElement:
                        heap.set_element(ref, 3, wide);
                        expected[3] = wide;
                        break;
                    case Writer::Append:
                        heap.append(ref, wide);
                        expected.push_back(wide);
                        break;
                    case Writer::CopyIn8: {
                        auto in = expected;
                        in[1] = wide;
                        heap.copy_in(ref, in.data(), in.size(), ElementWidth::W8);
                        expected = in;
                        break;
                    }
                    case Writer::CopyInWider: {
                        const auto wider = static_cast<ElementWidth>(bytes_of(width) * 2);
                        auto values = expected;
                        values[0] = wide;
                        const auto in = packed(values, wider);
                        heap.copy_in(ref, in.data(), values.size(), wider);
                        expected = values;
                        break;
                    }
                    default:
                        break;
                    }
                    check(elements_of(heap, ref) == expected, what + ": every element reads back exactly");
                    std::vector<std::uint64_t> visited;
                    heap.visit_elements(ref, [&](std::uint64_t bits) { visited.push_back(bits); });
                    check(visited == expected, what + ": visit_elements of a widened collection");
                    check_view(heap, ref, expected, ElementWidth::W8, what + ": widened");
                    check(heap.declared_width(ref) == width, what + ": the declared width stays");
                    check(heap.find(handle) == ref, what + ": the Ref and the handle stay valid");
                    const auto added = writer == Writer::Append ? 1U : 0U;
                    check_equal(heap.cells(ref), before + added, what + ": the cells do not change");
                    // It stays wide; a narrow value is still exact.
                    heap.set_element(ref, 0, 1);
                    expected[0] = 1;
                    check(elements_of(heap, ref) == expected && heap.elements(ref).width == ElementWidth::W8,
                          what + ": a later narrow value");
                    if (kind == EntryKind::List) {
                        for (std::uint64_t i = 0; i < 20; ++i) {
                            heap.append(ref, i);
                            expected.push_back(i);
                        }
                        heap.remove(ref, 2);
                        expected.erase(expected.begin() + 2);
                        check(elements_of(heap, ref) == expected, what + ": growth and removal after widening");
                    }
                    // A narrow collection with equal elements is the same.
                    for (std::size_t i = 0; i < expected.size(); ++i) expected[i] &= mask_of(width);
                    for (std::size_t i = 0; i < expected.size(); ++i) heap.set_element(ref, i, expected[i]);
                    const auto narrow = live(heap, heap.create_collection(kind, 2, width, expected));
                    check(heap.elements(narrow).width == width, what + ": the comparison partner is narrow");
                    if (kind == EntryKind::List) {
                        while (heap.version(narrow) != heap.version(ref)) heap.advance_version(narrow);
                    }
                    check(Heap::same(heap, ref, heap, narrow) && Heap::same(heap, narrow, heap, ref),
                          what + ": same() ignores the storage width");
                    std::vector<unsigned char> out(expected.size() * bytes_of(width));
                    heap.copy_out(ref, out.data(), width);
                    check(out == packed(expected, width), what + ": copy_out of a widened collection");
                }
            }
        }
    }
}

NEURA_TEST(heap, a_view_shows_the_storage_at_the_time_it_is_taken) {
    // A view taken before a widening store must not be used after it; a
    // fresh view shows the eight-byte storage.
    for (const auto width : narrow_widths) {
        for (const auto kind : {EntryKind::Array, EntryKind::List}) {
            Heap heap;
            auto values = narrow_values(9, width);
            const auto ref = live(heap, heap.create_collection(kind, 1, width, values));
            check_view(heap, ref, values, width, label(kind, width) + ": before");
            heap.set_element(ref, 8, ~std::uint64_t{0});
            values[8] = ~std::uint64_t{0};
            check_view(heap, ref, values, ElementWidth::W8, label(kind, width) + ": a fresh view after widening");
        }
    }
    Heap heap;
    const auto text = live(heap, heap.create_text(EntryKind::Bytes, 1, std::string("\x00\xff\x80", 3)));
    const auto view = heap.elements(text);
    check(view.width == ElementWidth::W1 && view.length == 3 && std::memcmp(view.data, "\x00\xff\x80", 3) == 0,
          "a bytes entry is viewed at one byte");
}

NEURA_TEST(heap, reused_blocks_start_as_created) {
    // Fill entries of many block sizes with set bits, drop them by free()
    // and by a sweep, and create the same shapes again: nothing of the old
    // contents shows.
    Heap heap;
    const auto make_round = [&](bool dirty) {
        std::vector<std::uint64_t> handles;
        for (std::size_t fields = 0; fields <= 40; ++fields) {
            const auto h = heap.create_object(1, fields);
            handles.push_back(h);
            const auto ref = live(heap, h);
            if (dirty) {
                for (std::uint32_t f = 0; f < fields; ++f) heap.set_field(ref, f, ~std::uint64_t{0});
                heap.ensure_identity(ref);
                heap.mark(ref);
            } else {
                check(heap.identity(ref) == 0 && !heap.marked(ref), "a reused object has no identity or mark");
                for (std::uint32_t f = 0; f < fields; ++f) {
                    check(!heap.initialized(ref, f) && heap.field(ref, f) == 0, "a reused object's fields are new");
                }
            }
        }
        for (const auto width : all_widths) {
            for (std::size_t length = 0; length <= 40; ++length) {
                for (const auto kind : {EntryKind::Array, EntryKind::List}) {
                    const auto values = narrow_values(length, width, length);
                    const auto h = heap.create_collection(kind, 1, width, values);
                    handles.push_back(h);
                    const auto ref = live(heap, h);
                    if (dirty) {
                        for (std::size_t i = 0; i < length; ++i) heap.set_element(ref, i, mask_of(width));
                        if (kind == EntryKind::List) heap.append(ref, 1);
                    } else {
                        check(elements_of(heap, ref) == values && heap.version(ref) == 0 &&
                                  heap.elements(ref).width == width,
                              "a reused collection holds what it was created with");
                    }
                    const auto f = heap.create_filled(kind, 1, width, length, 0);
                    handles.push_back(f);
                    if (dirty) {
                        for (std::size_t i = 0; i < length; ++i) heap.set_element(live(heap, f), i, mask_of(width));
                    } else {
                        check(elements_of(heap, live(heap, f)) == std::vector<std::uint64_t>(length, 0),
                              "a reused filled collection is filled");
                    }
                }
            }
        }
        for (std::size_t length = 0; length <= 300; length += 13) {
            const std::string bytes(length, dirty ? '\xff' : 'a');
            const auto h = heap.create_text(EntryKind::Text, 1, bytes);
            handles.push_back(h);
            check_equal(std::string(heap.text(live(heap, h))), bytes, "text in a reused block");
        }
        return handles;
    };
    for (int round = 0; round < 3; ++round) {
        const auto dirty = make_round(true);
        // Half by free(), the rest by a sweep with nothing marked but what
        // make_round marked (objects), whose marks the first sweep clears.
        for (std::size_t i = 0; i < dirty.size(); i += 2) heap.free(dirty[i]);
        heap.sweep([](std::uint64_t, std::uint64_t) {});
        heap.sweep([](std::uint64_t, std::uint64_t) {});
        check_equal(heap.next_live(0), std::uint64_t{0}, "every entry dropped");
        make_round(false);
        heap.sweep([](std::uint64_t, std::uint64_t) {});
        check_equal(heap.next_live(0), std::uint64_t{0}, "clean round dropped");
    }
}

// A flag at or above the field count belongs to no field: only a stray write
// sets it, into the header's two bytes or into the last word after them.
NEURA_TEST(heap, the_check_finds_an_initialized_flag_past_the_last_field) {
    for (const auto count : {0U, 1U, 8U, 15U, 16U, 17U, 79U, 80U, 81U}) {
        Heap heap;
        const auto handle = heap.create_object(7, count);
        for (unsigned i = 0; i < count; ++i) heap.set_field(live(heap, handle), i, i);
        check_equal(heap.check(), std::string{}, "every field initialized");
        const auto* page = static_cast<const unsigned char*>(
            static_cast<const void*>(heap.handle_table()->pages[handle >> Heap::handle_page_bits()]));
        unsigned char* const* entries = nullptr;
        std::memcpy(&entries, page + Heap::page_entries_offset(), sizeof entries);
        auto* entry = entries[handle & Heap::handle_page_mask()];
        for (std::size_t flag = count; flag < Heap::header_bits + 64 * Heap::initialized_words(count); ++flag) {
            entry[Heap::field_flag_offset(flag)] ^= Heap::field_flag_mask(flag);
            check(heap.check() == "an initialized field past the last of handle " + std::to_string(handle),
                  "a stray flag " + std::to_string(flag) + " of " + std::to_string(count) + " fields");
            entry[Heap::field_flag_offset(flag)] ^= Heap::field_flag_mask(flag);
        }
        check_equal(heap.check(), std::string{}, "the flags are as they were");
    }
}

NEURA_TEST(heap, published_layout_matches_the_operations) {
    // Native code reads entries at these offsets; read them here through the
    // address a view exposes and check them against the operations.
    Heap heap;
    const std::array<std::uint64_t, 3> values{1, 0xffff, 7};
    const auto array = live(heap, heap.create_collection(EntryKind::Array, 11, ElementWidth::W2, values));
    const auto* data = static_cast<const unsigned char*>(heap.elements(array).data);
    const auto* header = data - Heap::inline_data_offset();
    check_equal(static_cast<int>(header[Heap::kind_offset()]), static_cast<int>(EntryKind::Array), "kind byte");
    check_equal(static_cast<int>(header[Heap::declared_width_offset()]), 2, "declared width byte");
    check_equal(static_cast<int>(header[Heap::storage_width_offset()]), 2, "storage width byte");
    check((header[Heap::flags_offset()] & Heap::inline_flag_mask()) != 0, "inline flag");
    std::uint32_t type = 0;
    std::memcpy(&type, header + Heap::type_offset(), 4);
    check_equal(type, std::uint32_t{11}, "type word");
    std::uint64_t length = 0;
    std::memcpy(&length, header + Heap::length_offset(), 8);
    check_equal(length, std::uint64_t{3}, "length word");
    const unsigned char* pointer = nullptr;
    std::memcpy(&pointer, header + Heap::data_offset(), sizeof pointer);
    check(pointer == data, "data pointer of an inline array");
    heap.mark(array);
    check((header[Heap::flags_offset()] & Heap::marked_flag_mask()) != 0, "mark flag");
    heap.set_element(array, 0, std::uint64_t{1} << 40);
    check(header[Heap::storage_width_offset()] == 8 && (header[Heap::flags_offset()] & Heap::inline_flag_mask()) == 0,
          "a widened array is not inline");
    std::memcpy(&pointer, header + Heap::data_offset(), sizeof pointer);
    check(pointer == heap.elements(array).data, "data pointer of a widened array");

    const auto list = live(heap, heap.create_collection(EntryKind::List, 12, ElementWidth::W4, values));
    heap.append(list, 9);
    // A list's buffer is separate from its header, which the operations
    // do not expose; its elements are at the storage width.
    const auto* list_data = static_cast<const unsigned char*>(heap.elements(list).data);
    std::uint32_t third = 0;
    std::memcpy(&third, list_data + 2 * 4, 4);
    check_equal(third, std::uint32_t{7}, "a list's buffer holds W4 elements");
    check_equal(Heap::first_field_offset(0), std::size_t{24}, "fields of an object without fields");
    check_equal(Heap::first_field_offset(16), std::size_t{24}, "all flags in the header");
    check_equal(Heap::first_field_offset(17), std::size_t{32}, "one extra flag word");
    check_equal(Heap::first_field_offset(80), std::size_t{32}, "last bit of the first extra word");
    check_equal(Heap::first_field_offset(81), std::size_t{40}, "two extra flag words");
    check_equal(Heap::first_field_offset(145), std::size_t{48}, "three extra flag words");
}

namespace {

struct Walks {
    std::vector<std::uint64_t> each;
    std::vector<std::uint64_t> next;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> dropped;
    std::size_t pages = 0;
};

// The live entries by for_each() and by next_live(), in order.
void walk(const Heap& heap, Walks& walks) {
    heap.for_each([&](std::uint64_t handle, Heap::Ref) { walks.each.push_back(handle); });
    for (auto h = heap.next_live(0); h != 0; h = heap.next_live(h)) walks.next.push_back(h);
}

// Three entries that stay live, then `cycles` allocations of garbage that
// sweeps (every 100 allocations) and free() (every seventh) drop.
Walks after_cycles(std::size_t cycles) {
    Heap heap;
    const std::array<std::uint64_t, 3> keep{heap.create_object(1, 2), heap.create_text(EntryKind::Text, 2, "kept"),
                                           heap.create_filled(EntryKind::List, 3, ElementWidth::W4, 3, 7)};
    const auto mark_kept = [&](std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) heap.mark(live(heap, keep[i]));
    };
    for (std::size_t i = 0; i < cycles; ++i) {
        const auto h = heap.create_filled(EntryKind::Array, 1, ElementWidth::W1, i % 50, 1);
        if (i % 7 == 0) heap.free(h);
        if (i % 100 == 99) {
            mark_kept(3);
            heap.sweep([](std::uint64_t, std::uint64_t) {});
        }
    }
    mark_kept(3);
    heap.sweep([](std::uint64_t, std::uint64_t) {});
    Walks walks;
    walk(heap, walks);
    // Nothing left to drop but keep[2]: the pages are the first and the
    // page of the next handle.
    mark_kept(2);
    heap.sweep([&](std::uint64_t handle, std::uint64_t cells) { walks.dropped.emplace_back(handle, cells); });
    walks.pages = heap.last_sweep_pages();
    return walks;
}

} // namespace

NEURA_TEST(heap, walks_do_not_grow_with_the_handles_ever_assigned) {
    const auto few = after_cycles(1000);
    const auto many = after_cycles(100000);
    const std::vector<std::uint64_t> kept{1, 2, 3};
    check(few.each == kept && many.each == kept, "for_each visits the live entries only");
    check(few.next == kept && many.next == kept, "next_live visits the live entries only");
    check(few.dropped == many.dropped &&
              few.dropped == std::vector<std::pair<std::uint64_t, std::uint64_t>>{{3, 4}},
          "a sweep drops the same entry with the same cells");
    check_equal(few.pages, std::size_t{2}, "pages a sweep visits after 10^3 cycles");
    check_equal(many.pages, few.pages, "pages a sweep visits after 10^5 cycles");
}

NEURA_TEST(heap, reserved_handle_pages_are_not_live_or_swept_early) {
    Heap heap;
    heap.prefetch_handle_pages(4608);
    for (std::uint64_t handle = 1; handle <= 4096; ++handle) {
        check_equal(heap.create_object(0, 2), handle, "handles remain consecutive");
    }
    check_equal(heap.handle_table()->count, std::uint64_t{19}, "reserve does not pass the handle limit's page");
    check(heap.last_handle() == 4096 && !heap.find(4097) && heap.next_live(4096) == 0, "future handles stay invalid");
    check(heap.mark(live(heap, 4096)), "mark the first object in the last live page");
    std::uint64_t swept = 0;
    heap.sweep([&](std::uint64_t handle, std::uint64_t cells) {
        check(handle <= 4095 && cells == 3, "only assigned, unmarked entries release cells");
        ++swept;
    });
    check(swept == 4095 && heap.last_sweep_pages() == 17 && heap.next_live(0) == 4096, "skip the reserved tail");
    for (std::uint64_t handle = 4097; handle <= 4608; ++handle) {
        check_equal(heap.create_object(0, 0), handle, "allocate through the preserved reserve");
    }
    check(heap.check().empty() && !heap.find(4609), "heap and cap stay consistent");
}

NEURA_TEST(heap, walks_skip_released_pages_between_live_ones) {
    // Ten full pages (handles 1 to 2560, pages 0 to 10); live entries are
    // left in the first, a middle, and the last page, freed one by one.
    Heap heap;
    for (int i = 0; i < 2560; ++i) heap.create_object(1, 1);
    const std::vector<std::uint64_t> kept{1, 1280, 2560};
    for (std::uint64_t h = 1; h <= 2560; ++h) {
        if (std::find(kept.begin(), kept.end(), h) == kept.end()) heap.free(h);
    }
    Walks walks;
    walk(heap, walks);
    check(walks.each == kept && walks.next == kept, "the walks find the three entries in handle order");
    check_equal(heap.next_live(300), std::uint64_t{1280}, "next_live from inside a released page");
    check_equal(heap.next_live(1279), std::uint64_t{1280}, "next_live from the handle before");
    check_equal(heap.next_live(2560), std::uint64_t{0}, "nothing after the last");
    check_equal(heap.next_live(std::numeric_limits<std::uint64_t>::max()), std::uint64_t{0}, "the largest handle");
    for (const auto h : kept) heap.mark(live(heap, h));
    std::vector<std::uint64_t> dropped;
    heap.sweep([&](std::uint64_t handle, std::uint64_t) { dropped.push_back(handle); });
    check(dropped.empty(), "nothing dropped");
    check_equal(heap.last_sweep_pages(), std::size_t{3}, "the sweep visits the three pages with entries");
    heap.mark(live(heap, 2560));
    heap.sweep([&](std::uint64_t handle, std::uint64_t) { dropped.push_back(handle); });
    check(dropped == std::vector<std::uint64_t>{1, 1280}, "a sweep drops in handle order");
    check_equal(heap.create_object(1, 0), std::uint64_t{2561}, "handles keep counting");
    walks = {};
    walk(heap, walks);
    check(walks.each == (std::vector<std::uint64_t>{2560, 2561}) && walks.next == walks.each, "walks after the sweep");
}

// The allocator takes its chunks from the system, which may put one right
// after another (macOS does), so the address one past the end of a chunk
// is the start of the next. Heap::check() and Heap::snapshot() place every
// block and bump range by these lookups; which chunks are adjacent must
// change neither.
NEURA_TEST(heap, a_chunk_that_follows_another_owns_the_address_between_them) {
    const auto size = Heap::chunk_size();
    // Addresses only: nothing here is read or written.
    auto* const base = reinterpret_cast<unsigned char*>(std::uintptr_t{1} << 30);
    for (const bool later_first : {false, true}) {
        const std::vector<unsigned char*> chunks = later_first ? std::vector{base + size, base} : std::vector{base, base + size};
        const std::size_t first = later_first ? 1 : 0, second = later_first ? 0 : 1;
        const auto label = std::string(later_first ? "the later chunk first" : "the earlier chunk first") + ": ";
        check_equal(Heap::chunk_holding(chunks, base), static_cast<std::ptrdiff_t>(first), label + "the start of the first");
        check_equal(Heap::chunk_holding(chunks, base + size - 8), static_cast<std::ptrdiff_t>(first), label + "its last block");
        check_equal(Heap::chunk_holding(chunks, base + size), static_cast<std::ptrdiff_t>(second),
                    label + "one past the end of the first is the start of the second");
        check_equal(Heap::chunk_holding(chunks, base + 2 * size - 8), static_cast<std::ptrdiff_t>(second), label + "the second's last block");
        check_equal(Heap::chunk_holding(chunks, base + 2 * size), std::ptrdiff_t{-1}, label + "one past the end of both");
        check_equal(Heap::chunk_holding(chunks, base - 8), std::ptrdiff_t{-1}, label + "before both");
        check_equal(Heap::chunk_holding(chunks, base + size - 1), static_cast<std::ptrdiff_t>(first),
                    label + "the last byte of a range ending there is in the first chunk");
        check_equal(Heap::chunk_holding(chunks, base + 2 * size - 1), static_cast<std::ptrdiff_t>(second), label + "and there in the second");
    }
}

// A heap that fills several chunks of several classes, frees, and takes
// the blocks again is consistent at every step and its bump ranges and
// free lists are places in its chunks.
NEURA_TEST(heap, a_heap_over_several_chunks_checks_consistent) {
    if (!Heap::native_allocation()) return;
    Heap heap;
    std::vector<std::uint64_t> made;
    for (std::size_t i = 0; i < 4000; ++i) {
        const auto fields = i % 7 == 0 ? 11 : (i % 3);
        made.push_back(heap.create_object(static_cast<std::uint32_t>(i % 5), fields));
        if (i % 11 == 5) heap.free(made[i / 2]);
        if (i % 500 == 499) check(heap.check().empty(), "consistent after " + std::to_string(i) + ": " + heap.check());
    }
    check(heap.check().empty(), "consistent at the end: " + heap.check());
}

// A heap's chunks are cut from groups, in address order, so a short run
// that uses a few size classes takes one mapping from the system and not
// one per class. The next heap of the thread takes the group again.
NEURA_TEST(heap, the_first_chunks_of_a_heap_lie_side_by_side) {
    if (!Heap::native_allocation() || Heap::chunks_in_group() == 1) return;
    std::uintptr_t before = 0;
    for (int run = 0; run < 3; ++run) {
        Heap heap;
        std::uintptr_t first = 0;
        for (std::size_t i = 0; i < Heap::chunks_in_group(); ++i) {
            const auto c = Heap::allocator_class_of(Heap::object_block_bytes(i + 1));
            heap.create_object(1, i + 1);
            const auto chunk = reinterpret_cast<std::uintptr_t>(heap.native_allocator()->next[c]) / Heap::chunk_size();
            if (i == 0) first = chunk;
            check_equal(chunk - first, static_cast<std::uintptr_t>(i), "chunk " + std::to_string(i) + " follows the one before");
        }
        if (run == 1) before = first;
        if (run == 2) check_equal(first, before, "the next heap takes the group the last one left");
        check(heap.check().empty(), "consistent: " + heap.check());
    }
}

// Every allocation that a growing heap makes may fail: the entry is not
// made, and the heap stays consistent and goes on. The second group of
// chunks is among them.
NEURA_TEST(heap, a_heap_goes_on_after_any_refused_allocation) {
    if (!Heap::native_allocation()) return;
    const std::size_t entries = (Heap::chunks_in_group() + 2) * Heap::chunk_size() / Heap::object_block_bytes(200);
    bool later_group = false;
    for (std::size_t nth = 1; nth < 10000; ++nth) {
        std::size_t made = 0, refused = 0, found = 0;
        bool fired = false;
        std::string state;
        // A thread of its own has no groups left from another heap.
        std::thread([&] {
            Heap heap;
            AllocationFault fault(nth);
            for (std::size_t i = 0; i < entries; ++i) {
                try {
                    heap.create_object(1, 200);
                    ++made;
                } catch (const std::bad_alloc&) {
                    ++refused;
                    if (made * Heap::object_block_bytes(200) > (Heap::chunks_in_group() - 1) * Heap::chunk_size()) later_group = true;
                }
            }
            fired = fault.fired();
            fault.disarm();
            heap.for_each([&](std::uint64_t, Heap::Ref) { ++found; });
            state = heap.check();
        }).join();
        const auto label = "allocation " + std::to_string(nth) + ": ";
        check_equal(refused, static_cast<std::size_t>(fired ? 1 : 0), label + "one refusal");
        check_equal(found, made, label + "the heap has the entries it made");
        check(state.empty(), label + "consistent: " + state);
        if (!fired) break;
    }
    check(later_group, "the group after the first was refused too");
}

namespace {

// Entries of every kind and of sizes on both sides of the pool's largest
// block, among small objects as a program makes them, for the sweeps below.
class MixedHeap {
public:
    explicit MixedHeap(std::uint32_t seed) : random_(seed) {}

    std::uint64_t next(std::uint64_t below) {
        random_ = random_ * 6364136223846793005U + 1442695040888963407U;
        return (random_ >> 33) % below;
    }

    // `odd` entries need a sweep that reads them; `widen` stores a value
    // too wide for an array's elements.
    void add(std::size_t entries, bool odd, bool widen) {
        for (std::size_t i = 0; i < entries; ++i) {
            const auto pick = next(odd ? 24 : 20);
            std::uint64_t h = 0;
            if (pick < 12) {
                h = heap.create_object(1, next(5));
                if (heap.length(heap.find(h)) != 0) heap.set_field(heap.find(h), 0, h);
            } else if (pick < 14) {
                h = heap.create_object(1, 5 + next(120));
            } else if (pick < 16) {
                h = heap.create_text(EntryKind::Text, 2, std::string(next(200), 'a'));
            } else if (pick < 18) {
                h = heap.create_collection(EntryKind::List, 3, next(2) != 0 ? ElementWidth::W1 : ElementWidth::W8, {});
                // Its cells change after it was made, also past the pool.
                for (auto n = next(20) == 0 ? next(500) : next(12); n != 0; --n) heap.append(heap.find(h), n % 100);
            } else if (pick < 20) {
                h = heap.create_collection(EntryKind::Array, 4, ElementWidth::W2, std::vector<std::uint64_t>(next(60), 7));
                if (widen && heap.length(heap.find(h)) != 0) heap.set_element(heap.find(h), 0, 1U << 20);
            } else if (pick < 22) {
                h = heap.create_text(EntryKind::Bytes, 2, std::string(1900 + next(3000), 'b'));
            } else {
                h = heap.create_object(1, 250 + next(50));
            }
            static_cast<void>(h);
        }
    }

    Heap heap;

private:
    std::uint64_t random_;
};

// The ranges of released handles are the ones an ordered set of the same
// handles has, whatever the order they come in: at the end, close to it, far
// from it, and each of them again after a read.
NEURA_TEST(heap, released_handles_are_the_ranges_of_their_set) {
    const auto ranges_of = [](const std::set<std::uint64_t>& handles) {
        std::vector<nvm::ReleasedHandles::Range> ranges;
        for (const auto handle : handles) {
            if (!ranges.empty() && ranges.back().second + 1 == handle) ranges.back().second = handle;
            else ranges.emplace_back(handle, handle);
        }
        return ranges;
    };
    std::mt19937 random(7);
    for (int round = 0; round < 60; ++round) {
        nvm::ReleasedHandles released;
        nvm::ReleasedHandles other;
        std::set<std::uint64_t> reference;
        // The handles of open regions, innermost last, as a run makes them.
        std::vector<std::vector<std::uint64_t>> open(1);
        std::uint64_t last = 0;
        const auto spread = 1 + round % 5;
        const auto read_every = round % 3 == 0 ? 1 : round % 3 == 1 ? 97 : 100000;
        for (int step = 0; step < 4000; ++step) {
            const auto choice = random() % 10;
            if (choice < 2 && open.size() < static_cast<std::size_t>(2 + round % 12)) {
                open.emplace_back();
            } else if (choice < 7) {
                last += 1 + (random() % 4 == 0 ? random() % static_cast<unsigned>(spread) : 0);
                open[random() % 3 == 0 ? random() % open.size() : open.size() - 1].push_back(last);
            } else if (open.size() > 1 || step % 1000 == 999) {
                for (const auto handle : open.back()) {
                    released.add(handle);
                    reference.insert(handle);
                }
                open.pop_back();
                if (open.empty()) open.emplace_back();
            }
            if (step % read_every == 0) check(released.ranges() == ranges_of(reference), "the ranges");
        }
        check(released.ranges() == ranges_of(reference), "the ranges at the end");
        for (std::uint64_t handle = 0; handle <= last + 1; ++handle)
            check(released.contains(handle) == reference.contains(handle), "handle " + std::to_string(handle));
        for (const auto& [first, end] : released.ranges()) other.restore(first, end);
        check(other == released, "ranges put back are the same");
        released.clear();
        check(released.ranges().empty() && !released.contains(1), "nothing is left");
    }
    // A handle added again changes nothing: at the end, at each place of the
    // newest range and of one near it, in one far from the end, and among
    // those that wait for their place.
    for (const bool read_between : {false, true}) {
        nvm::ReleasedHandles released;
        std::set<std::uint64_t> reference;
        const auto add = [&](std::uint64_t handle) {
            released.add(handle);
            reference.insert(handle);
            if (read_between) check(released.ranges() == ranges_of(reference), "after " + std::to_string(handle));
        };
        for (std::uint64_t handle = 20; handle <= 30; ++handle) add(handle);
        for (const std::uint64_t handle : {30, 20, 25, 29, 31, 31}) add(handle);
        for (std::uint64_t handle = 50; handle <= 400; handle += 10) add(handle);
        for (const std::uint64_t handle : {400, 390, 370, 25, 20, 31, 60, 32, 32, 19, 25, 61, 60, 59, 401, 400}) add(handle);
        check(released.ranges() == ranges_of(reference), "ranges with handles added again");
        check(released.contains(28) && !released.contains(33), "the first range");
    }
    std::mt19937 again(11);
    for (int round = 0; round < 300; ++round) {
        nvm::ReleasedHandles released;
        std::set<std::uint64_t> reference;
        const auto limit = 20 + again() % 2000;
        for (int step = 0; step < 400; ++step) {
            const auto handle = 1 + again() % limit;
            released.add(handle);
            reference.insert(handle);
            if (step % (1 + round % 90) == 0) check(released.ranges() == ranges_of(reference), "ranges of any handles");
        }
        check(released.ranges() == ranges_of(reference), "ranges of any handles at the end");
    }
    {
        // Those that wait are gone too, though nothing read the ranges.
        nvm::ReleasedHandles released;
        for (std::uint64_t handle = 10; handle <= 400; handle += 10) released.add(handle);
        released.add(15);
        released.clear();
        check(!released.contains(15) && released.ranges().empty(), "nothing waits after clear()");
    }
    // One long region with entries between those of a great many short ones.
    nvm::ReleasedHandles released;
    for (std::uint64_t handle = 2; handle < 400000; handle += 4) released.add(handle);
    for (std::uint64_t handle = 1; handle < 400000; handle += 4) released.add(handle);
    check(released.ranges().size() == 100000 && released.ranges().front() == std::pair<std::uint64_t, std::uint64_t>{1, 2} &&
              released.ranges().back() == std::pair<std::uint64_t, std::uint64_t>{399997, 399998},
          "each joins its neighbour");
}

} // namespace

// A collection that marks in the pages leaves the heap, its free lists
// included, as one that marks in the entries leaves it, and reports the
// same cells: over whole and minor collections, with entries on some pages
// that a sweep must read, in some rounds.
NEURA_TEST(heap, a_collection_by_page_marks_is_one_by_entry_marks) {
    if (!Heap::native_allocation()) return;
    for (std::uint32_t seed = 1; seed <= 6; ++seed) {
        MixedHeap pages(seed), entries(seed);
        std::uint64_t frontier = 0;
        for (int round = 0; round < 24; ++round) {
            const auto text = "seed " + std::to_string(seed) + " round " + std::to_string(round) + ": ";
            const bool odd = round % 3 == 2, widen = seed == 6 && round >= 20;
            for (auto* side : {&pages, &entries}) side->add(700, odd, widen);
            check(pages.heap.snapshot() == entries.heap.snapshot(), text + "the heaps start alike");
            const bool young = frontier != 0 && round % 4 != 0;
            // Most of a page survives, some of it, or none.
            const auto keep = std::array<std::uint64_t, 4>{0, 1, 5, 9}[static_cast<std::size_t>(round / 2) % 4];
            std::uint64_t dead_cells = 0;
            std::vector<std::uint64_t> dead;
            for (auto h = pages.heap.next_live(young ? frontier : 0); h != 0; h = pages.heap.next_live(h)) {
                const bool lives = pages.next(10) < keep;
                static_cast<void>(entries.next(10));
                if (lives) {
                    check(pages.heap.mark_in_page(h, live(pages.heap, h)) && pages.heap.marked_in_page(h) &&
                              !pages.heap.mark_in_page(h, live(pages.heap, h)),
                          text + "marked once");
                    entries.heap.mark(live(entries.heap, h));
                } else {
                    dead.push_back(h);
                    dead_cells += pages.heap.cells(live(pages.heap, h));
                }
            }
            std::uint64_t by_page = 0, by_entry = 0;
            const auto count_pages = [&](std::uint64_t cells) { by_page += cells; };
            const auto count_entries = [&](std::uint64_t, std::uint64_t cells) { by_entry += cells; };
            if (young) {
                pages.heap.sweep_marked_pages(frontier, 0, count_pages);
                entries.heap.sweep_young(frontier, count_entries);
            } else {
                frontier = pages.heap.last_handle() - 300;
                pages.heap.sweep_marked_pages(0, frontier, count_pages);
                entries.heap.sweep_arm_old(count_entries, frontier);
            }
            check_equal(by_page, dead_cells, text + "the cells of the dead entries");
            check_equal(by_entry, dead_cells, text + "the cells of the dead entries, read");
            for (const auto h : dead) check(!pages.heap.find(h), text + "a dead entry is gone");
            check_equal(pages.heap.check(), std::string(), text + "consistent");
            check_equal(entries.heap.check(), std::string(), text + "consistent, read");
            check(pages.heap.snapshot() == entries.heap.snapshot(), text + "the heaps end alike");
            // Which entries are old, which a snapshot leaves out: a write to
            // one that has lost its flag is hidden from the next minor
            // collection.
            for (auto h = pages.heap.next_live(0); h != 0; h = pages.heap.next_live(h)) {
                const auto old = is_old(pages.heap, h);
                check(old == is_old(entries.heap, h), text + "the same entries are old");
                check(old == (h <= frontier), text + "the entries up to the frontier are old");
            }
        }
    }
}

// A sweep by page marks frees dead entries that lie one after another in
// rows (Heap::dead_row). What breaks a row (an entry that lives, a list, a
// block of another class, a handle freed before) breaks it at every place in
// it, and the heap ends as one swept entry by entry, free lists included, and
// again after both have allocated from what was freed.
NEURA_TEST(heap, a_sweep_in_rows_frees_what_a_sweep_by_entry_does) {
    if (!Heap::native_allocation()) return;
    enum class Break { None, Lives, List, Class, Freed };
    for (const auto kind : {Break::None, Break::Lives, Break::List, Break::Class, Break::Freed}) {
        for (std::uint64_t place = 0; place < 70; ++place) {
            const auto text = "break " + std::to_string(static_cast<int>(kind)) + " at " + std::to_string(place) + ": ";
            Heap pages, entries;
            std::uint64_t expected = 0;
            for (auto* heap : {&pages, &entries}) {
                // Past a page and more than one chunk of the class.
                for (std::uint64_t i = 0; i < 3000; ++i) {
                    const bool breaks = i % 70 == place;
                    if (breaks && kind == Break::List) {
                        const auto list = heap->create_collection(EntryKind::List, 3, ElementWidth::W8, {});
                        heap->append(heap->find(list), i);
                    } else {
                        heap->create_object(1, breaks && kind == Break::Class ? 9 : 2);
                    }
                }
                if (kind != Break::Freed) continue;
                for (std::uint64_t i = place; i < 3000; i += 70) heap->free(i + 1);
            }
            for (int round = 0; round < 2; ++round) {
                expected = 0;
                for (auto h = pages.next_live(0); h != 0; h = pages.next_live(h)) {
                    if (kind == Break::Lives && (h - 1) % 70 == place) {
                        pages.mark_in_page(h, live(pages, h));
                        entries.mark(live(entries, h));
                    } else {
                        expected += pages.cells(live(pages, h));
                    }
                }
                std::uint64_t by_page = 0, by_entry = 0;
                pages.sweep_marked_pages(0, 0, [&](std::uint64_t cells) { by_page += cells; });
                entries.sweep([&](std::uint64_t, std::uint64_t cells) { by_entry += cells; });
                check_equal(by_page, expected, text + "the cells of the dead entries");
                check_equal(by_entry, expected, text + "the cells of the dead entries, read");
                check_equal(pages.check(), std::string(), text + "consistent");
                check(pages.snapshot() == entries.snapshot(), text + "the heaps end alike");
                for (auto* heap : {&pages, &entries}) {
                    for (int i = 0; i < 1500; ++i) heap->create_object(1, i % 5 == 0 ? 9 : 2);
                }
                check_equal(pages.check(), std::string(), text + "consistent with new entries");
                check(pages.snapshot() == entries.snapshot(), text + "the heaps allocate alike");
            }
        }
    }
}

// A mark in a page that is taken back leaves no trace, and marks in the
// pages can go to the entries before the sweep.
NEURA_TEST(heap, page_marks_are_taken_back_or_moved_to_the_entries) {
    Heap heap;
    for (int i = 1; i <= 1000; ++i) heap.create_object(1, 2);
    const auto list = heap.create_filled(EntryKind::List, 1, ElementWidth::W8, 5, 0);
    for (const std::uint64_t h : {std::uint64_t{3}, std::uint64_t{4}, std::uint64_t{700}, list})
        check(heap.mark_in_page(h, live(heap, h)), "marked");
    heap.unmark_in_page(4, live(heap, 4));
    check(heap.marked_in_page(3) && !heap.marked_in_page(4) && !heap.marked_in_page(1 << 20), "taken back");
    std::uint64_t cells = 0;
    heap.sweep_marked_pages(0, 0, [&](std::uint64_t n) { cells += n; });
    check(heap.find(3) && heap.find(700) && heap.find(list) && !heap.find(4), "the marked survive");
    check_equal(cells, std::uint64_t{3 * 998}, "the others are freed");
    check_equal(heap.check(), std::string(), "consistent");
    check(heap.mark_in_page(700, live(heap, 700)) && heap.mark_in_page(list, live(heap, list)), "marked again");
    heap.page_marks_to_entries();
    check(heap.marked(live(heap, 700)) && heap.marked(live(heap, list)) && !heap.marked(live(heap, 3)) &&
              !heap.marked_in_page(700),
          "the marks are in the entries");
    cells = 0;
    heap.sweep([&](std::uint64_t, std::uint64_t n) { cells += n; });
    check(heap.find(700) && heap.find(list) && !heap.find(3), "two survive");
    check_equal(cells, std::uint64_t{3}, "one freed");
    check_equal(heap.check(), std::string(), "consistent at the end");
}

// A run can end while a collection marks. Its marks and their counts end
// with it, whether the heap goes and the thread's next heap takes its pages,
// or the heap is reset for another run.
NEURA_TEST(heap, marks_end_with_the_run) {
    const auto collect = [](Heap& heap, std::uint64_t keep, std::uint64_t dead, const std::string& what) {
        check_equal(heap.check(), std::string(), what + ": consistent");
        check(!heap.marked_in_page(keep), what + ": no mark is left");
        for (std::uint64_t h = 1; h <= keep; ++h) heap.mark_in_page(h, live(heap, h));
        std::uint64_t cells = 0;
        heap.sweep_marked_pages(0, 0, [&](std::uint64_t n) { cells += n; });
        check_equal(cells, 3 * dead, what + ": the cells of the dead entries");
        check_equal(heap.check(), std::string(), what + ": consistent after the collection");
    };
    std::thread([&] { // It has no pages of an earlier heap.
        {
            Heap heap;
            for (int i = 0; i < 700; ++i) heap.create_object(1, 2);
            for (std::uint64_t h = 1; h <= 600; ++h) heap.mark_in_page(h, live(heap, h));
        }
        Heap heap;
        for (int i = 0; i < 700; ++i) heap.create_object(1, 2);
        collect(heap, 5, 695, "the next heap");
    }).join();
    Heap heap;
    for (int i = 0; i < 300; ++i) heap.create_object(1, 2);
    const auto counters = heap.text_counters();
    const auto watermark = heap.watermark();
    for (int run = 0; run < 3; ++run) {
        for (int i = 0; i < 700; ++i) heap.create_object(1, 2);
        // The baseline has no marks: a run that began a collection is not
        // reused (Machine::can_reuse_after_run()).
        for (std::uint64_t h = 301; h <= 900; ++h) heap.mark_in_page(h, live(heap, h));
        heap.reset_above(watermark, counters);
        check(heap.last_handle() == 300 && heap.find(300) && !heap.find(301), "the baseline is left");
        check_equal(heap.check(), std::string(), "consistent after a reset");
    }
    for (int i = 0; i < 700; ++i) heap.create_object(1, 2);
    collect(heap, 300, 700, "a heap that was reset");
}

// A whole collection makes the entries behind its frontier young again, also
// those that were old before it.
NEURA_TEST(heap, a_whole_collection_by_page_marks_decides_who_is_old) {
    if (!Heap::native_allocation()) return;
    Heap heap;
    for (int i = 0; i < 700; ++i) heap.create_object(1, 2);
    for (const std::uint64_t frontier : {std::uint64_t{600}, std::uint64_t{100}, std::uint64_t{0}, std::uint64_t{700}}) {
        for (std::uint64_t h = 1; h <= 700; ++h) heap.mark_in_page(h, live(heap, h));
        heap.sweep_marked_pages(0, frontier, [](std::uint64_t) { check(false, "nothing is dead"); });
        for (const std::uint64_t h : {std::uint64_t{1}, std::uint64_t{100}, std::uint64_t{101}, std::uint64_t{600}, std::uint64_t{601}, std::uint64_t{700}})
            check(is_old(heap, h) == (h <= frontier), "entry " + std::to_string(h) + ", frontier " + std::to_string(frontier));
    }
}

// The entries on both sides of the end of the mapped handle table are read,
// swept and found alike.
NEURA_TEST(heap, handles_go_on_past_the_mapped_table) {
    Heap heap;
    const auto below = heap.create_object(1, 1);
    heap.prepare_native_handles();
    if (heap.mapped_handles() == 0) return;
    const auto end = heap.mapped_handles();
    heap.native_allocator()->last = end - 2;
    const auto last = heap.create_object(1, 1), past = heap.create_object(1, 1);
    check(last == end - 1 && past == end, "a handle on each side");
    heap.set_field(live(heap, past), 0, 77);
    check_equal(heap.field(live(heap, past), 0), std::uint64_t{77}, "the field past the table");
    check(heap.next_live(below) == last && heap.next_live(last) == past, "found in order");
    heap.mark_in_page(past, live(heap, past));
    std::uint64_t cells = 0;
    heap.sweep_marked_pages(0, 0, [&](std::uint64_t n) { cells += n; });
    check(cells == 4 && heap.next_live(0) == past, "the marked one stays");
    check_equal(heap.check(), std::string(), "consistent");
}

#ifdef NEURA_HEAP_FLAT_TABLE
// Entries on every kind of handle page: the table's start, its middle, on both
// sides of its end, and past it. Returns their handles; field 0 holds each.
std::vector<std::uint64_t> entries_past_the_table(Heap& heap) {
    heap.prepare_native_handles();
    const auto end = heap.mapped_handles();
    std::vector<std::uint64_t> handles;
    for (const auto from : {std::uint64_t{0}, std::uint64_t{300}, std::uint64_t{262'140}, std::uint64_t{5'000'000}, end - 3, end + 700}) {
        heap.native_allocator()->last = from;
        for (int i = 0; i < 6; ++i) {
            handles.push_back(heap.create_object(1, 1));
            heap.set_field(live(heap, handles.back()), 0, handles.back());
        }
    }
    return handles;
}

void all_there(const Heap& heap, const std::vector<std::uint64_t>& handles, const std::string& label) {
    std::uint64_t at = 0;
    for (const auto h : handles) {
        check_equal(heap.next_live(at), h, label + ": the next entry");
        check_equal(heap.field(live(heap, h), 0), h, label + ": its field");
        at = h;
    }
    check(heap.next_live(at) == 0, label + ": no other entry");
    check_equal(heap.check(), std::string(), label + ": consistent");
}

// A heap that has passed the end of its table gets a larger one, once, with
// every entry under its handle. The next heap starts with an ordinary one.
NEURA_TEST(heap, a_table_is_extended_when_its_handles_are_used_up) {
    std::uint64_t first = 0;
    {
        Heap heap;
        heap.create_object(1, 1);
        check(!heap.extend_flat_table(), "a heap without a table");
        heap.prepare_native_handles();
        first = heap.mapped_handles();
        if (first == 0) return;
        check(!heap.extend_flat_table(), "a table with room");
    }
    {
        Heap heap;
        auto handles = entries_past_the_table(heap);
        all_there(heap, handles, "before");
        check(heap.extend_flat_table(), "extended");
        check(heap.mapped_handles() > first, "larger");
        all_there(heap, handles, "after");
        check(!heap.extend_flat_table(), "only once");
        // New entries on the page in use and on new pages, then a sweep that
        // leaves every second one.
        for (int i = 0; i < 1000; ++i) {
            handles.push_back(heap.create_object(1, 1));
            heap.set_field(live(heap, handles.back()), 0, handles.back());
        }
        all_there(heap, handles, "more");
        std::vector<std::uint64_t> kept;
        for (std::size_t i = 0; i < handles.size(); i += 2) {
            kept.push_back(handles[i]);
            heap.mark_in_page(handles[i], live(heap, handles[i]));
        }
        heap.sweep_marked_pages(0, 0, [](std::uint64_t) {});
        all_there(heap, kept, "swept");
        for (const auto h : kept) heap.free(h);
        all_there(heap, {}, "freed");
    }
    {
        // On both sides of the larger table's end, before it is there and after.
        Heap heap;
        auto handles = entries_past_the_table(heap);
        heap.native_allocator()->last = (std::uint64_t{1} << 32) - 3;
        for (int i = 0; i < 6; ++i) {
            handles.push_back(heap.create_object(1, 1));
            heap.set_field(live(heap, handles.back()), 0, handles.back());
        }
        check(heap.extend_flat_table(), "extended late");
        all_there(heap, handles, "past both");
        handles.push_back(heap.create_object(1, 1));
        heap.set_field(live(heap, handles.back()), 0, handles.back());
        all_there(heap, handles, "past both, one more");
        // The pages past the first table's end had slots of their own. Other
        // pages, past the second one's, take them.
        for (const auto h : handles) heap.free(h);
        handles.clear();
        for (int i = 0; i < 4; ++i) {
            heap.native_allocator()->last += 256;
            handles.push_back(heap.create_object(1, 1));
            heap.set_field(live(heap, handles.back()), 0, handles.back());
        }
        all_there(heap, handles, "on pages used again");
    }
    {
        // An entry on the first and the last slot of every handle page over the
        // first stretches, and on both sides of each of their borders.
        constexpr std::uint64_t page = 256, pages = 5 * 1024;
        Heap heap;
        heap.prepare_native_handles();
        std::vector<std::uint64_t> handles;
        for (std::uint64_t at = 1; at <= pages; ++at) {
            heap.native_allocator()->last = at * page - 2;
            for (int i = 0; i < 2; ++i) {
                handles.push_back(heap.create_object(1, 1));
                heap.set_field(live(heap, handles.back()), 0, handles.back());
            }
        }
        heap.native_allocator()->last = first + 5;
        handles.push_back(heap.create_object(1, 1));
        heap.set_field(live(heap, handles.back()), 0, handles.back());
        check(heap.extend_flat_table(), "extended with many entries");
        all_there(heap, handles, "many entries");
    }
    const auto resident = [] {
        std::uint64_t all = 0, held = 0;
        std::ifstream("/proc/self/statm") >> all >> held;
        return held * static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE));
    };
    {
        // No page is missing on the table's last stretches, and one is on the
        // stretch before them.
        constexpr std::uint64_t page = 256, stretch = 1024;
        Heap heap;
        heap.prepare_native_handles();
        std::vector<std::uint64_t> handles;
        for (auto at = first / page - 3 * stretch; at < first / page + 2; ++at) {
            if (at == first / page - 2 * stretch - 1) continue;
            heap.native_allocator()->last = at * page + at % (page - 1);
            handles.push_back(heap.create_object(1, 1));
            heap.set_field(live(heap, handles.back()), 0, handles.back());
        }
        check(heap.extend_flat_table(), "extended with its end full");
        all_there(heap, handles, "its end full");
        std::vector<std::uint64_t> kept;
        for (std::size_t i = 0; i < handles.size(); ++i) {
            if (i % 700 == 0) kept.push_back(handles[i]);
            else heap.free(handles[i]);
        }
        all_there(heap, kept, "its end thinned out");
    }
    {
        // One entry on each of many stretches: the larger table takes little
        // memory for each.
        constexpr std::uint64_t apart = 256 * 1024;
        const auto held = resident();
        Heap heap;
        heap.prepare_native_handles();
        std::vector<std::uint64_t> handles;
        for (std::uint64_t at = 1; at <= 100; ++at) {
            heap.native_allocator()->last = at * apart + 5;
            handles.push_back(heap.create_object(1, 1));
            heap.set_field(live(heap, handles.back()), 0, handles.back());
        }
        heap.native_allocator()->last = first + 5;
        handles.push_back(heap.create_object(1, 1));
        heap.set_field(live(heap, handles.back()), 0, handles.back());
        check(heap.extend_flat_table(), "extended with entries far apart");
        check(resident() < held + (std::uint64_t{50} << 20), "a table with few entries takes little memory");
        all_there(heap, handles, "entries far apart");
        // Past the first table's end too, pages without an entry go back.
        const auto extended = resident_table_bytes(heap);
        constexpr std::uint64_t page = 256, pages = 20 * 1024;
        std::vector<std::uint64_t> passing;
        for (std::uint64_t at = 1; at <= pages; ++at) {
            heap.native_allocator()->last = first + at * page + 5;
            passing.push_back(heap.create_object(1, 1));
        }
        check(resident_table_bytes(heap) > extended + pages * page * sizeof(void*) / 2, "the larger table's pages are in memory");
        for (const auto h : passing) heap.free(h);
        check(resident_table_bytes(heap) < extended + pages * page * sizeof(void*) / 2, "and go back with their entries");
        all_there(heap, handles, "pages past the first table given back");
    }
    // A heap that was rewound to few handles gives its larger table back too.
    const auto addresses = [] {
        std::uint64_t pages = 0;
        std::ifstream("/proc/self/statm") >> pages;
        return pages * static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE));
    };
    std::uint64_t extended = 0;
    {
        Heap heap;
        const auto handles = entries_past_the_table(heap);
        const auto before = addresses();
        check(heap.extend_flat_table(), "extended to be rewound");
        extended = addresses();
        const auto more = (heap.mapped_handles() - first) * sizeof(void*);
        if (extended != 0) check(extended < before + more + (std::uint64_t{1} << 30), "the first table's addresses are given back");
        for (const auto h : handles) heap.free(h);
        heap.native_allocator()->last = 6;
    }
    if (extended != 0) check(addresses() + first * sizeof(void*) < extended, "the larger table's addresses are given back");
    Heap next;
    next.prepare_native_handles();
    check_equal(next.mapped_handles(), first, "the next heap's table");
    all_there(next, {}, "the next heap");
}

// Without the addresses for a larger table the heap goes on with the one it has.
NEURA_TEST(heap, a_table_that_cannot_be_extended_stays) {
    Heap heap;
    auto handles = entries_past_the_table(heap);
    const auto first = heap.mapped_handles();
    if (first == 0) return;
    std::uint64_t pages = 0;
    std::ifstream("/proc/self/statm") >> pages;
    rlimit before{};
    if (pages == 0 || ::getrlimit(RLIMIT_AS, &before) != 0) return;
    auto limited = before;
    limited.rlim_cur = std::min<rlim_t>(before.rlim_max, pages * static_cast<rlim_t>(::sysconf(_SC_PAGESIZE)) + (rlim_t{1} << 30));
    check(::setrlimit(RLIMIT_AS, &limited) == 0, "an address limit");
    const bool extended = heap.extend_flat_table();
    check(::setrlimit(RLIMIT_AS, &before) == 0, "the former limit");
    check(!extended && heap.mapped_handles() == first, "the same table");
    all_there(heap, handles, "refused");
    for (int i = 0; i < 1000; ++i) {
        handles.push_back(heap.create_object(1, 1));
        heap.set_field(live(heap, handles.back()), 0, handles.back());
    }
    check(!heap.extend_flat_table(), "asked for once");
    all_there(heap, handles, "refused, more");
}
#endif

// A native result needs two blocks at once. With one left in their class,
// nothing is made and the caller goes on without native code.
NEURA_TEST(heap, a_native_result_needs_both_its_blocks) {
    if (!Heap::native_allocation()) return;
    Heap heap;
    const auto size = Heap::object_block_bytes(2);
    const auto c = Heap::allocator_class_of(size);
    heap.create_object(1, 2);
    const auto* pool = heap.native_allocator();
    const auto left = [&] { return static_cast<std::size_t>(pool->end[c] - pool->next[c]) / Heap::allocator_class_size(c); };
    const std::string payload(size - 24, 'x'); // a text whose block is of that class
    while (left() != 2) heap.create_object(1, 2);
    check(heap.try_fast_utf8_result(1, 2, payload, true) != 0, "two blocks are enough");
    while (left() != 1) heap.create_object(1, 2);
    const auto last = heap.last_handle();
    const auto* next = pool->next[c];
    check_equal(heap.try_fast_utf8_result(1, 2, payload, true), std::uint64_t{0}, "one is not");
    check(heap.last_handle() == last && pool->next[c] == next, "nothing was made");
    check_equal(heap.check(), std::string(), "consistent");
}

NEURA_TEST(heap, a_reset_reuses_a_contiguous_tail_in_place) {
    if (!Heap::native_allocation()) return;
    Heap heap;
    heap.create_object(1, 2);
    const auto watermark = heap.watermark();
    const auto c = Heap::allocator_class_of(Heap::object_block_bytes(2));
    const auto* pool = heap.native_allocator();
    const auto start = pool->next[c];
    const auto baseline = heap.text_counters();
    for (unsigned round = 0; round < 4; ++round) {
        for (unsigned i = 0; i < 20; ++i) heap.create_object(1, 2);
        heap.reset_above(watermark, baseline);
        check(pool->next[c] == start && !pool->free[c], "the range starts at the first freed block");
        check_equal(heap.check(), std::string(), "consistent after resetting the range");
    }
}

#ifndef NEURA_WASM_RUNTIME
NEURA_TEST(heap, a_saved_pool_restores_each_bump_range_across_requests) {
    Heap heap;
    const auto kept = heap.create_object(7, 1);
    heap.set_field(live(heap, kept), 0, 123);
    const auto watermark = heap.watermark();
    const auto counters = heap.text_counters();
    heap.save_pool_for_reuse();
    const auto* pool = heap.native_allocator();
    const auto initial = pool->next[Heap::allocator_class_of(Heap::object_block_bytes(1))];
    const auto c = Heap::allocator_class_of(Heap::object_block_bytes(100));
    for (unsigned run = 0; run < 8; ++run) {
        const auto first = heap.create_object(7, 1);
        heap.create_object(1, 100);
        const auto* next = pool->next[c];
        const auto list = heap.create_collection(EntryKind::List, 2, ElementWidth::W8, {});
        for (unsigned i = 0; i < 32; ++i) heap.append(live(heap, list), i + run);
        heap.create_text(EntryKind::Text, 3, "temporary");
        heap.free(first);
        heap.create_object(7, 1);
        heap.reset_above(watermark, counters);
        check_equal(heap.last_handle(), kept, "only the initial handle remains");
        check(!heap.find(first) && !heap.find(list), "temporary handles are gone");
        check_equal(heap.field(live(heap, kept), 0), std::uint64_t{123}, "the initial object survives");
        check_equal(heap.text_counters().allocations, counters.allocations, "the text count is restored");
        if (Heap::native_allocation()) {
            check(pool->next[Heap::allocator_class_of(Heap::object_block_bytes(1))] == initial, "the initial range");
            check(pool->next[c] + Heap::allocator_class_size(c) == next, "the first range of a new class");
            check(std::ranges::none_of(pool->free, [](void* p) { return p; }), "no links into rewound ranges");
        }
        check_equal(heap.check(), std::string(), "every block and page is accounted for");
    }
}

NEURA_TEST(heap, a_saved_pool_falls_back_to_individual_releases) {
    enum class Case { FreeList, SecondChunk, LargeList, LargeText, Widened, PageBoundary, Tracked };
    for (const auto which : {Case::FreeList, Case::SecondChunk, Case::LargeList, Case::LargeText, Case::Widened,
                             Case::PageBoundary, Case::Tracked}) {
        Heap heap;
        if (which == Case::Tracked) heap.track_gc_writes();
        const auto kept = heap.create_text(EntryKind::Text, 3, "permanent");
        if (which == Case::FreeList) {
            const auto first = heap.create_object(1, 200);
            heap.create_object(1, 200);
            heap.free(first);
        }
        const auto watermark = heap.watermark();
        const auto counters = heap.text_counters();
        heap.save_pool_for_reuse();
        for (unsigned run = 0; run < 3; ++run) {
            heap.create_object(1, 200);
            if (run == 0) {
                switch (which) {
                case Case::FreeList:
                case Case::SecondChunk:
                    for (int i = 0; i < 90; ++i) heap.create_object(1, 200);
                    break;
                case Case::LargeList: {
                    const auto list = heap.create_collection(EntryKind::List, 2, ElementWidth::W8, {});
                    for (int i = 0; i < 700; ++i) heap.append(live(heap, list), i);
                    break;
                }
                case Case::LargeText: {
                    // A block made before the heap takes it.
                    const auto source = heap.create_filled(EntryKind::Array, 2, ElementWidth::W1, 4000, 'z');
                    heap.create(Heap::Builder::text_of_elements(EntryKind::Text, 3, heap, live(heap, source)));
                    break;
                }
                case Case::Widened: {
                    const auto array = heap.create_filled(EntryKind::Array, 2, ElementWidth::W1, 10, 0);
                    heap.set_element(live(heap, array), 0, 256);
                    break;
                }
                case Case::PageBoundary:
                    while (heap.last_handle() <= Heap::handle_page_mask()) heap.create_object(7, 1);
                    break;
                case Case::Tracked: break;
                }
            }
            heap.reset_above(watermark, counters);
            check_equal(heap.last_handle(), watermark.last, "the original watermark");
            check(heap.text(live(heap, kept)) == "permanent", "the original text");
            check_equal(heap.check(), std::string(), "all blocks are accounted for after fallback");
        }
    }
}
#endif

#if defined(__GLIBC__) && !defined(NEURA_WASM_RUNTIME) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
// An object made with all its fields is the one that is made empty and filled
// field by field: the same flags, and none past the last field. Its block is
// one that a freed object left full.
NEURA_TEST(heap, an_object_made_with_its_fields_has_just_their_flags) {
    for (std::size_t count = 0; count <= 130; ++count) {
        const auto text = std::to_string(count) + " fields: ";
        Heap heap, reference;
        const std::vector<std::uint64_t> dirt(count, ~std::uint64_t{0});
        heap.free(heap.create_object(9, dirt));
        reference.free(reference.create_object(9, count));

        std::vector<std::uint64_t> fields(count);
        for (std::size_t i = 0; i < count; ++i) fields[i] = i * 3;
        const auto made = live(heap, heap.create_object(7, fields));
        const auto filled = live(reference, reference.create_object(7, count));
        for (std::size_t i = 0; i < count; ++i) {
            check(!Heap::same(heap, made, reference, filled), text + "a field is still missing in the other object");
            reference.set_field(filled, static_cast<std::uint32_t>(i), fields[i]);
        }
        check(Heap::same(heap, made, reference, filled), text + "the same fields and flags");
        for (std::size_t i = 0; i < count; ++i) {
            check(heap.initialized(made, static_cast<std::uint32_t>(i)), text + "field " + std::to_string(i) + " is set");
            check_equal(heap.field(made, static_cast<std::uint32_t>(i)), fields[i], text + "field " + std::to_string(i));
        }

        // One left half made, as by a trap, in the block of the full one.
        heap.free(heap.last_handle());
        const auto half = live(heap, heap.create_object(7, count));
        for (std::size_t i = 0; i < count / 2; ++i) heap.set_field(half, static_cast<std::uint32_t>(i), fields[i]);
        for (std::size_t i = 0; i < count; ++i) {
            check(heap.initialized(half, static_cast<std::uint32_t>(i)) == (i < count / 2),
                  text + "field " + std::to_string(i) + " of the half made object");
        }
    }
}

// The same run again and again needs no more storage than its first turns,
// whatever it leaves for the reset: a second chunk of a class, a block
// outside the pool, or one that a free list already held at the start.
NEURA_TEST(heap, a_repeated_run_keeps_no_storage_of_the_one_before) {
    enum class Case { SecondChunk, LargeList, ListAfterFallback, LargeText, Adopted, FreeBlock };
    for (const auto which : {Case::SecondChunk, Case::LargeList, Case::ListAfterFallback, Case::LargeText, Case::Adopted,
                             Case::FreeBlock}) {
        const auto text = "case " + std::to_string(static_cast<int>(which)) + ": ";
        Heap heap;
        const auto kept = heap.create_text(EntryKind::Text, 3, "permanent");
        // Every block but one of a chunk of the largest class is still to be
        // taken, and that one is on the free list.
        const std::size_t fields = 200, blocks = Heap::chunk_size() / Heap::allocator_class_size(
            Heap::allocator_class_of(Heap::object_block_bytes(fields)));
        std::size_t taken = 0;
        if (which == Case::FreeBlock) {
            const auto first = heap.create_object(1, fields);
            heap.create_object(1, fields);
            heap.free(first);
            taken = 1;
        }
        const auto watermark = heap.watermark();
        const auto counters = heap.text_counters();
        heap.save_pool_for_reuse();
        std::size_t before = 0;
        for (unsigned run = 0; run < 400; ++run) {
            switch (which) {
            case Case::SecondChunk:
                for (std::size_t i = 0; i < blocks + 5; ++i) heap.create_object(1, fields);
                break;
            case Case::ListAfterFallback:
                if (run == 0) for (std::size_t i = 0; i < blocks + 5; ++i) heap.create_object(1, fields);
                [[fallthrough]];
            case Case::LargeList: {
                const auto list = heap.create_collection(EntryKind::List, 2, ElementWidth::W8, {});
                const std::uint64_t length = which == Case::LargeList ? 700 : 150;
                for (std::uint64_t i = 0; i < length; ++i) heap.append(live(heap, list), i);
                break;
            }
            case Case::LargeText: {
                const auto source = heap.create_filled(EntryKind::Array, 2, ElementWidth::W1, 4000, 'z');
                heap.create(Heap::Builder::text_of_elements(EntryKind::Text, 3, heap, live(heap, source)));
                break;
            }
            case Case::Adopted: {
                const std::array<std::uint64_t, 16> words{};
                auto parcel = Heap::FinalizedWideArray::build(1, words);
                heap.adopt_wide_array(std::move(*parcel));
                break;
            }
            case Case::FreeBlock:
                for (std::size_t i = taken; i < blocks; ++i) {
                    const auto object = heap.create_object(1, fields);
                    for (std::uint32_t field = 0; field < fields; ++field) heap.set_field(live(heap, object), field, 7);
                }
                break;
            }
            heap.reset_above(watermark, counters);
            check(heap.text(live(heap, kept)) == "permanent", text + "the entry before the runs");
            check_equal(heap.check(), std::string(), text + "consistent after run " + std::to_string(run));
            const auto info = ::mallinfo2();
            if (run == 20) before = info.uordblks + info.hblkhd;
            if (run == 399)
                check(info.uordblks + info.hblkhd <= before + 32 * 1024, text + "the storage grows from run to run");
        }
    }
}
#endif

NEURA_TEST(heap, native_collection_literals_keep_their_width_and_publish_only_complete_entries) {
    if (!Heap::native_allocation()) return;
    for (const auto kind : {EntryKind::Array, EntryKind::List}) {
        for (const auto width : all_widths) {
            Heap heap;
            heap.track_gc_writes();
            const auto values = narrow_values(3, width);
            const auto make = [&] { return heap.try_fast_create_collection(kind, 7, width, values); };
            check_equal(make(), std::uint64_t{0}, "missing handle page");
            heap.create_collection(kind, 7, width, values);
            const auto last = heap.last_handle();
            if (width != ElementWidth::W8) {
                auto wide = values;
                wide.back() = mask_of(width) + 1;
                check_equal(heap.try_fast_create_collection(kind, 7, width, wide), std::uint64_t{0}, "needs widening");
                check_equal(heap.last_handle(), last, "widening left the watermark unchanged");
            }
            const auto h = make();
            check_equal(h, last + 1, "one new handle");
            if (!h) continue;
            const auto item = live(heap, h);
            check(heap.kind(item) == kind && heap.type(item) == 7 && heap.elements(item).width == width,
                  label(kind, width));
            check(heap.gc_dirty(item) && heap.version(item) == 0, "new entry visible to the collector");
            check(elements_of(heap, item) == values, "the literal kept all bits in order");
            check_equal(heap.check(), std::string(), "page accounting");
        }
    }
    Heap heap;
    heap.create_collection(EntryKind::List, 7, ElementWidth::W8, {});
    const auto* pool = heap.native_allocator();
    const auto* next = pool->next[Heap::list_entry_class()];
    const auto last = heap.last_handle();
    check_equal(heap.try_fast_create_collection(EntryKind::List, 7, ElementWidth::W8, narrow_values(8, ElementWidth::W8)),
                std::uint64_t{0}, "missing data block");
    check(heap.last_handle() == last && pool->next[Heap::list_entry_class()] == next, "no header consumed");
    check_equal(heap.check(), std::string(), "the empty list is intact");
}

// Blocks freed side by side are one run: it is taken from its first block
// to its last before the next run, and then the pool takes a new chunk.
NEURA_TEST(heap, free_runs_are_taken_in_address_order) {
    if (!Heap::native_allocation()) return;
    for (const std::size_t fields : {std::size_t{0}, std::size_t{2}, std::size_t{100}}) {
        Heap heap;
        const auto c = Heap::allocator_class_of(Heap::object_block_bytes(fields));
        const auto* pool = heap.native_allocator();
        std::vector<const void*> blocks{nullptr};
        const auto address = [&](std::uint64_t h) {
            std::uint64_t word = 0;
            std::memcpy(&word, static_cast<const void*>(heap.handle_table()->flat + h), sizeof word);
            return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(word));
        };
        heap.prepare_native_handles();
        do blocks.push_back(address(heap.create_object(1, fields)));
        while (pool->next[c] != pool->end[c]);
        const auto count = blocks.size() - 1;
        // Survivors 3 and 8: runs 1-2, 4-7 and from 9 on.
        for (const auto h : {std::uint64_t{3}, std::uint64_t{8}}) heap.mark_in_page(h, live(heap, h));
        heap.sweep_marked_pages(0, 0, [](std::uint64_t) {});
        check_equal(heap.check(), std::string(), "consistent with three runs");
        for (std::size_t i = 1; i <= count; ++i) {
            if (i == 3 || i == 8) continue;
            check(address(heap.create_object(1, fields)) == blocks[i], "block " + std::to_string(i) + " in address order");
        }
        check(pool->next[c] == pool->end[c] && pool->free[c] == nullptr, "every free block is taken");
        check_equal(heap.check(), std::string(), "consistent with none");
        // A block freed alone is the next one taken once the range is used up.
        heap.free(3);
        heap.free(8);
        check_equal(heap.check(), std::string(), "consistent with single blocks");
        check(address(heap.create_object(1, fields)) == blocks[8] && address(heap.create_object(1, fields)) == blocks[3],
              "single blocks, the last freed first");
    }
}

// Blocks taken in another order than they lie in are freed in that order, each
// a run of its own. A sweep that leaves many such runs joins neighbours, chunk
// by chunk, around the entries that live; a few runs, long runs and runs that
// are in order stay as they were freed.
NEURA_TEST(heap, a_sweep_joins_the_free_runs_of_blocks_taken_out_of_order) {
    if (!Heap::native_allocation()) return;
    for (const std::size_t fields : {std::size_t{0}, std::size_t{2}, std::size_t{100}}) {
        const auto c = Heap::allocator_class_of(Heap::object_block_bytes(fields));
        const auto size = Heap::allocator_class_size(c);
        // Every `step` blocks taken upwards, the steps themselves downwards.
        const auto runs_after = [&](std::size_t step, std::size_t steps, const std::vector<std::size_t>& survivors) {
            Heap heap;
            const auto* pool = heap.native_allocator();
            const auto count = step * steps;
            const auto text = std::to_string(fields) + " fields, " + std::to_string(steps) + " steps of " +
                              std::to_string(step) + ", " + std::to_string(survivors.size()) + " live: ";
            const auto address = [&](std::uint64_t h) {
                std::uint64_t word = 0;
                std::memcpy(&word, static_cast<const void*>(heap.handle_table()->flat + h), sizeof word);
                return static_cast<std::uintptr_t>(word);
            };
            heap.prepare_native_handles();
            std::vector<std::uintptr_t> blocks{0};
            for (std::size_t i = 1; i <= count; ++i) blocks.push_back(address(heap.create_object(1, fields)));
            while (pool->next[c] != pool->end[c]) heap.create_object(1, fields);
            const auto filled = heap.last_handle();
            // Freed one by one, the last freed is the first taken.
            for (std::size_t s = 0; s < steps; ++s)
                for (std::size_t i = step; i > 0; --i) heap.free(s * step + i);
            std::vector<std::uintptr_t> taken;
            for (std::size_t i = 0; i < count; ++i) taken.push_back(address(heap.create_object(1, fields)));
            for (std::size_t i = 0; i < count; ++i)
                check(taken[i] == blocks[(steps - 1 - i / step) * step + i % step + 1], text + "taken steps downwards");
            std::vector<std::uintptr_t> live_blocks;
            for (std::uint64_t h = count + 1; h <= filled; ++h) heap.mark_in_page(h, live(heap, h));
            for (const auto at : survivors) {
                heap.mark_in_page(filled + 1 + at, live(heap, filled + 1 + at));
                live_blocks.push_back(taken[at]);
            }
            heap.sweep_marked_pages(0, 0, [](std::uint64_t) {});
            check_equal(heap.check(), std::string(), text + "consistent after the sweep");
            // The free runs as the allocator will take them.
            std::vector<std::pair<std::uintptr_t, std::uintptr_t>> runs;
            for (auto run = reinterpret_cast<std::uintptr_t>(pool->free[c]); run != 0;) {
                const auto start = run & ~std::uintptr_t{1};
                std::uintptr_t words[2]{};
                std::memcpy(words, reinterpret_cast<const void*>(start), (run & 1U) != 0 ? sizeof *words : sizeof words);
                runs.emplace_back(start, (run & 1U) != 0 ? start + size : words[1]);
                run = words[0];
            }
            std::size_t free_blocks = 0;
            for (const auto& [start, end] : runs) {
                free_blocks += (end - start) / size;
                for (const auto at : live_blocks) check(at < start || at >= end, text + "no live block in a run");
            }
            check_equal(free_blocks, count - survivors.size(), text + "every dead block is in one run");
            std::vector<std::uintptr_t> again;
            for (std::size_t i = 0; i < free_blocks; ++i) again.push_back(address(heap.create_object(1, fields)));
            std::vector<std::uintptr_t> listed;
            for (const auto& [start, end] : runs)
                for (auto at = start; at < end; at += size) listed.push_back(at);
            check(again == listed, text + "the runs are taken in the order of the list");
            check_equal(heap.check(), std::string(), text + "consistent when they are taken");
            return runs;
        };
        const auto chunk = [](std::uintptr_t at) { return at / (std::uintptr_t{64} * 1024); };
        // Neighbours in one chunk are one run, however many they are.
        for (const auto& [step, steps] : {std::pair<std::size_t, std::size_t>{1, 40}, {3, 20}, {1, 5000}}) {
            const auto runs = runs_after(step, steps, {});
            for (std::size_t i = 1; i < runs.size(); ++i)
                check(chunk(runs[i].first) != chunk(runs[i - 1].first), "one run for each chunk");
        }
        // A live block parts the run it lies in.
        const auto parted = runs_after(1, 40, {4, 20, 21, 39});
        check_equal(parted.size(), std::size_t{3}, "three runs around the live blocks");
        for (std::size_t i = 1; i < parted.size(); ++i) check(parted[i - 1].second < parted[i].first, "in address order");
        check_equal(runs_after(1, 16, {}).size(), std::size_t{1}, "as many runs as are joined");
        check_equal(runs_after(1, 15, {}).size(), std::size_t{15}, "one run fewer is left alone");
        if (fields != 100) {
            check_equal(runs_after(63, 17, {}).size(), std::size_t{1}, "runs just short enough");
            check_equal(runs_after(64, 17, {}).size(), std::size_t{17}, "runs that are long enough are left alone");
        }
    }
}

// Joining leaves nothing behind in the chunks: the sweep after it, and one that
// joins another class, find all their runs.
NEURA_TEST(heap, free_runs_are_joined_again_by_every_sweep) {
    if (!Heap::native_allocation()) return;
    Heap heap;
    const auto* pool = heap.native_allocator();
    constexpr std::size_t count = 40;
    const std::array<std::size_t, 2> shapes{2, 6};
    heap.prepare_native_handles();
    // Live objects fill each chunk past the first `count` blocks, so that later
    // ones come from the free list.
    std::vector<std::uint64_t> stay;
    for (const auto fields : shapes) {
        const auto c = Heap::allocator_class_of(Heap::object_block_bytes(fields));
        for (std::size_t i = 0; i < count; ++i) heap.create_object(1, fields);
        while (pool->next[c] != pool->end[c]) stay.push_back(heap.create_object(1, fields));
    }
    const auto sweep = [&] {
        for (const auto h : stay) heap.mark_in_page(h, live(heap, h));
        heap.sweep_marked_pages(0, 0, [](std::uint64_t) {});
        check_equal(heap.check(), std::string(), "consistent after the sweep");
    };
    const auto runs_of = [&](std::size_t fields) {
        const auto c = Heap::allocator_class_of(Heap::object_block_bytes(fields));
        std::size_t runs = 0;
        for (auto run = reinterpret_cast<std::uintptr_t>(pool->free[c]); run != 0; ++runs) {
            std::uintptr_t next = 0;
            std::memcpy(&next, reinterpret_cast<const void*>(run & ~std::uintptr_t{1}), sizeof next);
            run = next;
        }
        return runs;
    };
    sweep();
    for (int round = 0; round < 4; ++round) {
        const auto text = "round " + std::to_string(round) + ": ";
        for (const auto fields : shapes) {
            const auto first = heap.last_handle() + 1;
            for (std::size_t i = 0; i < count; ++i) heap.create_object(1, fields);
            for (std::size_t i = 0; i < count; ++i) heap.free(first + i);
            for (std::size_t i = 0; i < count; ++i) heap.create_object(1, fields);
        }
        sweep();
        for (const auto fields : shapes) check_equal(runs_of(fields), std::size_t{1}, text + "one run");
    }
    // The runs of earlier sweeps do not count: fifteen are too few to join.
    const auto first = heap.last_handle() + 1;
    for (std::size_t i = 0; i < count; ++i) heap.create_object(1, shapes[0]);
    for (std::size_t i = 0; i < 15; ++i) heap.free(first + i);
    for (std::size_t i = 15; i < count; ++i) stay.push_back(first + i);
    for (std::size_t i = 0; i < 15; ++i) heap.create_object(1, shapes[0]);
    sweep();
    check_equal(runs_of(shapes[0]), std::size_t{15}, "a short sweep after longer ones leaves its runs");
}

// Two chunks whose blocks were taken by turns. The joined runs come chunk by
// chunk, in the order the sweep met the chunks and ahead of the blocks that
// were free before it, and are the same in every heap. A batch that a helper
// swept keeps its runs.
NEURA_TEST(heap, joined_free_runs_come_chunk_by_chunk_ahead_of_the_blocks_at_hand) {
    if (!Heap::native_allocation()) return;
    constexpr std::size_t fields = 2;
    const auto c = Heap::allocator_class_of(Heap::object_block_bytes(fields));
    const auto size = Heap::allocator_class_size(c);
    constexpr std::size_t turns = 300;
    // Runs as (chunk, first block, blocks), the chunks numbered as they were made.
    using Runs = std::vector<std::array<std::size_t, 3>>;
    const auto runs_after = [&](bool batch) {
        Heap heap;
        if (batch) heap.track_gc_writes();
        const auto* pool = heap.native_allocator();
        const auto address = [&](std::uint64_t h) {
            std::uint64_t word = 0;
            std::memcpy(&word, static_cast<const void*>(heap.handle_table()->flat + h), sizeof word);
            return static_cast<std::uintptr_t>(word);
        };
        heap.prepare_native_handles();
        std::array<std::vector<std::uint64_t>, 4> chunks;
        for (auto& chunk : chunks) {
            do chunk.push_back(heap.create_object(1, fields));
            while (pool->next[c] != pool->end[c]);
        }
        std::array<std::uintptr_t, 4> starts{};
        for (std::size_t i = 0; i < 4; ++i) starts[i] = address(chunks[i][0]);
        // The last freed is the first taken: 3, 1, 3, 1 and so on, upwards.
        for (std::size_t i = turns; i > 0; --i)
            for (const std::size_t chunk : {1, 3}) heap.free(chunks[chunk][i - 1]);
        const auto first = heap.last_handle() + 1;
        for (std::size_t i = 0; i < 2 * turns; ++i) heap.create_object(1, fields);
        check(address(first) == starts[3] && address(first + 1) == starts[1], "taken by turns");
        // Free before the sweep, each by itself.
        for (const std::size_t i : {10, 20, 30}) heap.free(chunks[2][i]);
        std::size_t alive = 0;
        for (std::uint64_t h = 1; h < first; ++h) {
            if (!heap.find(h)) continue;
            ++alive;
            if (batch) heap.mark_page(h);
            else heap.mark_in_page(h, live(heap, h));
        }
        if (batch) {
            Heap::SweepBatch swept;
            heap.sweep_pages(swept);
            check(swept.handles() >= 256, "the batch has a page of the dead at least");
            swept.sweep();
            swept.merge(heap);
        } else heap.sweep_marked_pages(0, 0, [](std::uint64_t) {});
        check_equal(heap.check(), std::string(), "consistent after the sweep");
        Runs runs;
        std::size_t free_blocks = 0;
        for (auto run = reinterpret_cast<std::uintptr_t>(pool->free[c]); run != 0;) {
            const auto start = run & ~std::uintptr_t{1};
            std::uintptr_t words[2]{};
            std::memcpy(words, reinterpret_cast<const void*>(start), (run & 1U) != 0 ? sizeof *words : sizeof words);
            const auto blocks = (run & 1U) != 0 ? 1 : (words[1] - start) / size;
            const auto of = [](std::uintptr_t at) { return at / Heap::chunk_size(); };
            const auto chunk = static_cast<std::size_t>(std::ranges::find(starts, of(start), of) - starts.begin());
            check(chunk < 4, "a run in one of the chunks");
            runs.push_back({chunk, (start - starts[chunk]) / size, blocks});
            free_blocks += blocks;
            run = words[0];
        }
        check_equal(free_blocks + alive, chunks[0].size() * 4, "every block is live or free");
        return runs;
    };
    const Runs joined{{3, 0, turns}, {1, 0, turns}, {2, 30, 1}, {2, 20, 1}, {2, 10, 1}};
    check(runs_after(false) == joined, "chunk by chunk, then the blocks that were free");
    check(runs_after(false) == joined, "the same in another heap");
#ifdef __linux__
    check(runs_after(true).size() >= 256, "a batch keeps its runs");
#endif
}

// The size arithmetic every heap allocation goes through
// (docs/lang/Collections.md "Indexing and safety"; docs/design/MemorySafety031.md,
// gap 13): a count, a width and a prefix whose bytes would pass PTRDIFF_MAX,
// a sum past its limit, and growth past its limit throw instead of wrapping.
NEURA_TEST(heap, size_arithmetic_refuses_what_would_wrap) {
    namespace d = nvm::detail;
    const auto max = d::addressable_bytes;
    const auto throws = [](auto f) {
        try {
            f();
        } catch (const std::bad_array_new_length&) {
            return true;
        }
        return false;
    };
    check_equal(d::allocation_bytes(3, 8, 16), std::size_t{40}, "an ordinary size");
    check_equal(d::allocation_bytes(max / 8, 8), max / 8 * 8, "the largest whole count of words");
    check(throws([&] { d::allocation_bytes(max / 8 + 1, 8); }), "one word more");
    check(throws([&] { d::allocation_bytes(max / 8, 8, 8); }), "the largest count plus a prefix");
    check(throws([&] { d::allocation_bytes(std::numeric_limits<std::size_t>::max(), 1); }), "a count past every size");
    check(throws([&] { d::allocation_bytes(0, 8, max + 1); }), "a prefix past PTRDIFF_MAX");
    check_equal(d::allocation_bytes(std::numeric_limits<std::size_t>::max(), 0), std::size_t{0}, "a width of zero");
    check_equal(d::add_elements(5, 6, 11), std::size_t{11}, "a sum at its limit");
    check(throws([&] { d::add_elements(5, 7, 11); }), "a sum past its limit");
    check(throws([&] { d::add_elements(12, 0, 11); }), "a start past its limit");
    check(throws([&] { d::add_elements(1, std::numeric_limits<std::size_t>::max(), std::numeric_limits<std::size_t>::max()); }),
          "a sum that would wrap");
    check_equal(d::grow_capacity(4, 5, 4, 100), std::size_t{8}, "growth doubles");
    check_equal(d::grow_capacity(60, 61, 4, 100), std::size_t{100}, "growth stops at its limit");
    check(throws([&] { d::grow_capacity(60, 101, 4, 100); }), "a request past the limit");
    // The element limit is the C++ library's vector limit, which can exceed
    // what eight-byte elements can address: such a size is refused by the
    // arithmetic above (a fail-stop), never wrapped.
    const auto at_limit = nvm::Heap::max_elements();
    check(at_limit <= (max - 64) / 8 || throws([&] { d::allocation_bytes(at_limit, 8, 64); }),
          "an eight-byte collection at the element limit is addressable or refused");
}

#if defined(NEURA_HEAP_ANNOTATE_LISTS) && !defined(_WIN32)
// Gap 6 of docs/design/MemorySafety031.md. In an AddressSanitizer build with
// NEURA_HEAP_ANNOTATE_LISTS, a read or write in a list's spare capacity
// [count, capacity) is a container overflow, and the elements below the count
// are addressable after every operation that moves it. Each access runs in a
// child process, which the sanitizer ends with its report.
NEURA_TEST(heap, an_access_in_a_lists_spare_capacity_is_reported_and_one_below_the_count_is_not) {
    enum class Access { LastElement, Spare, SpareAfterRemove, SpareAfterGrow };
    const auto in_child = [](Access access) {
        int fds[2];
        check(::pipe(fds) == 0, "a pipe for the report");
        const auto child = ::fork();
        check(child >= 0, "fork");
        if (child == 0) {
            ::close(fds[0]);
            ::dup2(fds[1], 2);
            Heap heap;
            const auto handle = heap.create_collection(EntryKind::List, 0, ElementWidth::W8, {});
            auto ref = heap.find(handle);
            const auto appended = access == Access::SpareAfterGrow ? 9 : 5;
            for (std::uint64_t i = 0; i < static_cast<std::uint64_t>(appended); ++i) heap.append(ref, i + 1);
            if (access == Access::SpareAfterRemove) heap.remove(ref, 0);
            const auto view = heap.elements(ref);
            const auto* data = static_cast<const volatile unsigned char*>(view.data);
            const auto index = access == Access::LastElement ? view.length - 1 : view.length;
            volatile unsigned char sink = data[index * 8];
            static_cast<void>(sink);
            ::_exit(0);
        }
        ::close(fds[1]);
        std::string report;
        char buffer[4096];
        for (ssize_t n; (n = ::read(fds[0], buffer, sizeof buffer)) > 0;) report.append(buffer, static_cast<std::size_t>(n));
        ::close(fds[0]);
        int status = 0;
        ::waitpid(child, &status, 0);
        return std::pair{status, report};
    };
    const auto [last_status, last_report] = in_child(Access::LastElement);
    check(WIFEXITED(last_status) && WEXITSTATUS(last_status) == 0 && last_report.empty(),
          "the last element is addressable: " + last_report);
    for (const auto [access, what] : {std::pair{Access::Spare, "the first spare element"},
                                      std::pair{Access::SpareAfterRemove, "the slot a removed element left"},
                                      std::pair{Access::SpareAfterGrow, "the spare capacity after growth"}}) {
        const auto [status, report] = in_child(access);
        check(!(WIFEXITED(status) && WEXITSTATUS(status) == 0), std::string(what) + ": the child did not end quietly");
        check(report.find("container-overflow") != std::string::npos, std::string(what) + ": reported as: " + report);
    }
}
#endif

} // namespace neura::testing
