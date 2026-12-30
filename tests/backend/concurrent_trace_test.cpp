// Exercise the real copied traversal and reconciliation without relying on
// the timing of any particular guest allocation or host scheduler.
#include "nvm/concurrent_gc.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

namespace {
using namespace neura::nvm;
using detail::TraceForest;
using Id = std::uint64_t;

void require(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "concurrent trace: %s\n", message);
        std::abort();
    }
}

struct Graph {
    Heap heap;
    std::vector<Id> roots;
    std::vector<Id> channels{0};

    Graph() { heap.track_gc_writes(); }
    Id add() {
        channels.push_back(0);
        return heap.create_object(0, 4);
    }
    void write(Id h, unsigned field, Id value) { heap.set_field(heap.find(h), field, value); }

    void edges(Heap::Ref ref, const auto& visit) const {
        constexpr std::array<std::size_t, 3> positions{0, 1, 3};
        heap.visit_fields_reverse(ref, positions, visit); // Lane two is scalar.
    }

    void capture(TraceForest& forest) {
        forest.begin(heap);
        while (forest.capture(heap, [&](auto ref, auto visit) { edges(ref, visit); }) ==
               TraceForest::Capture::More) {}
        require(forest.seed([&](auto visit) { for (auto id : roots) visit(id); }), "missing seed");
    }

    template<bool PageMarks = false>
    void compare(const TraceForest& forest) {
        require(forest.compatible(heap), "unexpected change of storage authority");
        // Independent current graph traversal with no copied input.
        std::vector<bool> expected(heap.last_handle() + 1);
        auto work = roots;
        while (!work.empty()) {
            const auto id = work.back();
            work.pop_back();
            const auto item = heap.find(id);
            if (!item || expected[id]) continue;
            expected[id] = true;
            for (auto field : {0u, 1u, 3u})
                if (heap.initialized(item, field)) work.push_back(heap.field(item, field));
            work.push_back(channels[id]);
        }
        forest.apply<PageMarks>(heap, [&](auto visit) { for (auto id : roots) visit(id); },
            [&](auto ref, auto visit) { edges(ref, visit); },
            [&](Id id, auto visit) { visit(channels[id]); }, [&](Id id) { return channels[id] != 0; }, work);
        require(work.empty(), "undrained owner queue");
        if constexpr (PageMarks) {
            Id expected_credit = 0;
            heap.for_each([&](Id id, Heap::Ref ref) {
                if (!expected[id]) expected_credit += heap.cells(ref);
            });
            Heap::SweepBatch batch;
            require(heap.sweep_pages(batch) == expected_credit, "page mark credit mismatch");
            batch.sweep();
            batch.merge(heap);
        } else {
            heap.for_each([&](Id id, Heap::Ref ref) {
                require(heap.marked(id, ref) == expected[id], "live mask mismatch");
            });
            heap.sweep([&](Id id, Id) { require(!expected[id], "reclaimed live object"); });
        }
        for (Id id = 1; id <= heap.last_handle(); ++id)
            require(static_cast<bool>(heap.find(id)) == expected[id], "survivor mismatch");
        require(heap.check().empty(), "heap invariant after adoption");
    }
};

template<bool PageMarks>
void differential() {
    std::mt19937 random(81071);
    for (unsigned trial = 0; trial < 512; ++trial) {
        Graph g;
        const unsigned count = 70 + random() % 150;
        for (unsigned i = 0; i < count; ++i) g.add();
        const auto id = [&] { return 1 + random() % count; };
        for (unsigned i = 1; i <= count; ++i) {
            g.write(i, 0, i == count ? 1 : i + 1);
            g.write(i, 2, id());
            if (random() % 3 == 0) g.write(i, 1, id());
        }
        g.roots = {1, id(), 0};
        TraceForest forest;
        g.capture(forest);
        // Worker is confined to numeric data. Destroy headers, churn
        // storage, drop entire branches and add new roots during traversal.
        std::thread worker([&] { forest.trace(); });
        for (unsigned i = 0; i < count / 5; ++i) {
            const auto h = id();
            if (!g.heap.find(h)) continue;
            switch (random() % 5) {
            case 0: g.heap.free(h); break;
            case 1: g.heap.restore_field(g.heap.find(h), 0, id(), false); break;
            case 2: g.write(h, 0, 0); break;
            case 3: g.write(h, 3, g.add()); break;
            default: g.channels[h] = id(); break;
            }
        }
        const auto fresh = g.add();
        g.write(fresh, 1, id());
        g.roots = {id(), id(), 0, fresh, fresh};
        if (trial % 8 == 0) g.roots.clear();
        worker.join();
        g.compare<PageMarks>(forest);
    }
}

void sequence_and_alias() {
    Heap heap;
    heap.track_gc_writes();
    const auto old = heap.create_object(0, 0);
    const auto fresh = heap.create_object(0, 0);
    const auto cell = heap.create_object(0, 1);
    const auto alias = heap.retain_storage(cell, heap.find(cell));
    const std::array<Id, 1> contents{old};
    const auto list = heap.create_collection(EntryKind::List, 0, ElementWidth::W8, contents);
    heap.set_field(heap.find(cell), 0, list);
    const auto edges = [&](Heap::Ref ref, const auto& offer) {
        if (heap.kind(ref) == EntryKind::List) heap.visit_elements_reverse(ref, offer);
        else if (!heap.leaf(ref)) offer(heap.field(ref, 0));
    };
    TraceForest forest;
    forest.begin(heap);
    require(forest.capture(heap, edges) == TraceForest::Capture::Ready, "alias capture");
    require(heap.gc_dirty(heap.find(cell)), "capture cleared a published backing's shared dirty bit");
    require(forest.seed([&](auto visit) { visit(list); }), "sequence seed");
    forest.trace();
    // Simulate a native data-pointer-only store. Just the coarse sequence
    // barrier is available even though the owner changed this precise row.
    heap.set_element(heap.find(list), 0, fresh);
    heap.clear_gc_dirty(heap.find(list));
    std::vector<Id> pending;
    forest.apply(heap, [&](auto visit) { visit(alias); }, edges, [](Id, auto) {},
                 [](Id) { return false; }, pending, true);
    Id credited = 0;
    heap.sweep([&](Id, Id cells) { credited += cells; });
    require(!heap.find(old) && heap.find(fresh) && !heap.find(cell) && heap.find(alias) &&
            heap.find(list) && credited == 1, "shared mark plane or sequence invalidation");
    require(heap.check().empty(), "aliased survivor consistency");
}

// Lists that machine code grows into blocks at hand while the worker traces
// the rows copied from them. The old blocks go straight to other lists, which
// hold names of dead objects: neither the trace nor the cut may read them.
void grown_lists() {
    if (!Heap::native_allocation()) return;
    const auto edges = [](const Heap& heap) {
        return [&heap](Heap::Ref ref, const auto& offer) {
            if (heap.kind(ref) == EntryKind::List) heap.visit_elements_reverse(ref, offer);
        };
    };
    const auto entry_of = [](Heap& heap, Id list) {
        void* entry = nullptr;
        std::memcpy(&entry, static_cast<const void*>(heap.handle_table()->flat + list), sizeof entry);
        return entry;
    };
    unsigned grown = 0;
    for (unsigned trial = 0; trial < 60; ++trial) {
        Heap heap;
        heap.prepare_native_handles();
        heap.track_gc_writes();
        std::vector<Id> lists, dead, kept, used;
        // Every size of a buffer has a free block.
        for (std::size_t n = 1; n <= 256; n *= 2) {
            for (int i = 0; i < 40; ++i) used.push_back(heap.create_filled(EntryKind::List, 1, ElementWidth::W8, n, 0));
        }
        for (int i = 0; i < 32; ++i) dead.push_back(heap.create_object(0, 0));
        for (unsigned i = 0; i < 48; ++i) {
            std::vector<Id> held;
            for (unsigned n = 0; n < (4U << i % 4); ++n) {
                held.push_back(heap.create_object(0, 0));
                kept.push_back(held.back());
            }
            lists.push_back(heap.create_collection(EntryKind::List, 1, ElementWidth::W8, held));
        }
        for (const auto id : used) heap.free(id);
        TraceForest forest;
        forest.begin(heap);
        while (forest.capture(heap, edges(heap)) == TraceForest::Capture::More) {}
        require(forest.seed([&](auto visit) { for (const auto id : lists) visit(id); }), "list seed");
        std::thread worker([&] { forest.trace(); });
        std::vector<Id> reusing;
        for (const auto id : lists) {
            if (id % 3 == trial % 3) continue;
            const auto ref = heap.find(id);
            const auto before = heap.elements(ref);
            require(!heap.gc_dirty(ref), "a copied row is clean");
            if (!heap.try_grow_list_entry(entry_of(heap, id))) continue;
            ++grown;
            require(heap.gc_dirty(ref), "growth left a copied row clean");
            // Once the pool's current range of that size is used up, the block
            // given back is the next one.
            const std::vector<Id> names(static_cast<std::size_t>(before.length), dead[id % dead.size()]);
            bool reused = false;
            for (int i = 0; i < 10'000 && !reused; ++i) {
                reusing.push_back(heap.create_collection(EntryKind::List, 1, ElementWidth::W8, names));
                reused = heap.elements(heap.find(reusing.back())).data == before.data;
            }
            require(reused, "the old block was not given back");
            kept.push_back(heap.create_object(0, 0));
            heap.append(ref, kept.back());
        }
        worker.join();
        std::vector<Id> pending;
        forest.apply(heap, [&](auto visit) { for (const auto id : lists) visit(id); }, edges(heap), [](Id, auto) {},
                     [](Id) { return false; }, pending);
        heap.sweep([](Id, Id) {});
        for (const auto id : lists) require(static_cast<bool>(heap.find(id)), "a list was reclaimed");
        for (const auto id : kept) require(static_cast<bool>(heap.find(id)), "an element of a grown list was reclaimed");
        for (const auto id : dead) require(!heap.find(id), "an old block kept an object alive");
        for (const auto id : reusing) require(!heap.find(id), "a dropped list survived");
        require(heap.check().empty(), "heap after lists grew inside a trace");
    }
    require(grown > 1000, "no list grew into a block at hand");
}

// Only the test waits. Taking a cut too early irrevocably rejects the
// packet, so retrying short sleeps can miss every completion under load.
void await_trace(const detail::ConcurrentGC& gc) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (gc.tracing()) {
        require(std::chrono::steady_clock::now() < deadline, "trace worker did not finish");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void cache() {
    Graph g;
    for (int i = 0; i < 60; ++i) g.add();
    for (Id i = 1; i < 60; ++i) g.write(i, 0, i + 1);
    g.roots = {1};
    detail::ConcurrentGC gc;
    const auto arm = [&] {
        gc.advance(g.heap, [](auto offer) { offer(1); },
                   [&](auto ref, auto offer) { g.edges(ref, offer); });
    };
    arm();
    await_trace(gc);
    const auto* forest = gc.take(g.heap, true);
    require(forest, "cache could not start");
    g.compare(*forest);
    gc.applied(60);
    // No capture can reset this coarse barrier while old rows remain in use.
    *gc.sequence_barrier() = 1;
    for (unsigned i = 0; i < 7; ++i) {
        arm();
        g.write(50, 0, g.add());
        require(gc.take(g.heap, true) == forest && *gc.sequence_barrier(), "lost cached version");
        g.compare(*forest);
        gc.applied(49);
    }
    require(gc.stats.cached == 7, "cache cut count");
    arm();
    require(!*gc.sequence_barrier(), "expired cache survived new capture");
    require(!gc.take(g.heap, false), "hard cut accepted refresh");
}

void fallback_merges_completed_sweep() {
    Graph g;
    const auto id = g.add();
    detail::ConcurrentGC gc;
    gc.advance(g.heap, [&](auto offer) { offer(id); },
               [&](auto ref, auto offer) { g.edges(ref, offer); });
    require(gc.running(), "worker unavailable");
    gc.take(g.heap, false);
    require(gc.can_sweep(g.heap) && gc.sweep(g.heap) == 5, "detached one dead object");
    // Join to force completion without racing a polling deadline. Production
    // cuts only poll. No later adoption is possible in this test.
    gc.close();
    require(gc.stats.reclaimed == 1 && gc.stats.swept_pages == 1, "worker sweep incomplete");
    const auto slot = Heap::allocator_class_of(Heap::object_block_bytes(4));
    const auto& head = g.heap.native_allocator()->free[slot];
    require(!head, "worker wrote directly to owner free chain");
    require(!gc.take(g.heap, false), "fallback adopted a forest");
    if (Heap::native_allocation()) require(head, "fallback stranded completed chain");
    gc.take(g.heap, false);
    require(g.heap.check().empty(), "chain merged twice");
}

void budgets() {
    Graph g;
    TraceForest forest;
    for (unsigned i = 0; i <= TraceForest::max_rows; ++i) g.add();
    for (Id i = 1; i <= TraceForest::max_rows; ++i) g.write(i, 0, i + 1);
    g.roots = {1};
    g.capture(forest);
    forest.trace();
    g.compare(forest); // Deep stack and an edge leaving the bounded cohort.
    forest.begin(g.heap);
    require(!forest.seed([](auto) {}), "empty capture accepted");
    forest.capture(g.heap, [&](auto ref, auto visit) { g.edges(ref, visit); });
    require(!forest.seed([](auto visit) {
        for (unsigned i = 0; i <= TraceForest::max_roots; ++i) visit(1);
    }), "root overflow accepted");
    const auto alias = g.heap.retain_storage(1, g.heap.find(1));
    g.heap.free(alias);
    require(!forest.compatible(g.heap), "transient alias did not revoke capture");
}

// A trace that nobody will take ends within one slice of steps, wherever it is
// asked to; until then it goes on as if it had not been asked. In a chain no
// row is finished before the trace has reached the end, in a fan every row at
// once.
void stopped_trace(bool chain) {
    Graph g;
    constexpr unsigned rows = 10 * TraceForest::slice_rows;
    for (unsigned i = 0; i < rows; ++i) g.add();
    if (chain) {
        for (Id i = 1; i < rows; ++i) g.write(i, i % 2, i + 1);
        g.roots = {1};
    } else {
        for (Id i = 1; i <= rows; ++i) g.roots.push_back(i);
    }
    TraceForest whole;
    g.capture(whole);
    unsigned asks = 0;
    require(whole.trace([&] { return ++asks == 0; }), "a trace stopped on its own");
    require(whole.size() == rows && asks >= rows / TraceForest::slice_rows, "a trace that is rarely asked");
    g.compare(whole);
    for (unsigned at = 1; at <= asks; ++at) {
        TraceForest forest;
        g.capture(forest);
        unsigned asked = 0;
        require(!forest.trace([&] { return ++asked == at; }), "a stopped trace passed for a whole one");
        require(asked == at, "a stopped trace went on");
        require(forest.size() <= at * TraceForest::slice_rows, "a stopped trace went further than its slices");
    }
}

// The end of an execution can meet its helper before, in and after a trace.
void close_while_tracing() {
    Graph g;
    for (unsigned i = 0; i < 20'000; ++i) g.add();
    for (Id i = 1; i < 20'000; ++i) g.write(i, 0, i + 1);
    for (int i = 0; i < 40; ++i) {
        detail::ConcurrentGC gc;
        while (!gc.stats.started)
            gc.advance(g.heap, [](auto offer) { offer(1); }, [&](auto ref, auto offer) { g.edges(ref, offer); });
        std::this_thread::sleep_for(std::chrono::microseconds(20 * (i % 20)));
        const auto bytes = detail::RetiredBlocks::minimum_block;
        require(gc.staging().add(detail::allocate_unpooled(bytes), bytes), "staging failed");
        gc.flush();
        gc.close();
        require(!gc.tracing(), "a closed helper still traces");
        require(gc.stats.released == gc.stats.submitted, "release drain at the end");
    }
    require(g.heap.check().empty(), "a closed helper changed the heap");
}

void wide_row() {
    Graph g;
    for (int i = 0; i < 3; ++i) g.add();
    g.write(1, 0, 2);
    g.write(2, 0, 3);
    g.roots = {1};
    TraceForest forest;
    forest.begin(g.heap);
    const auto visit = [&](auto item, auto offer) {
        if (item == g.heap.find(2)) for (unsigned i = 0; i < TraceForest::slice_edges; ++i) offer(0);
        g.edges(item, offer);
    };
    require(forest.capture(g.heap, visit) == TraceForest::Capture::More, "expected wide row");
    require(forest.capture(g.heap, visit) == TraceForest::Capture::Ready, "capture did not resume");
    require(forest.seed([](auto offer) { offer(1); }), "wide seed");
    forest.trace();
    g.compare(forest);
}

void handoff() {
    Graph g;
    g.heap.enable_chunk_reserve();
    for (int i = 0; i < 30; ++i) g.add();
    for (Id i = 1; i < 30; ++i) g.write(i, 0, i + 1);
    g.roots = {1};
    detail::ConcurrentGC gc;
    for (int i = 0; i < 300; ++i) {
        gc.refill(g.heap);
        gc.advance(g.heap, [](auto offer) { offer(1); },
                   [&](auto ref, auto offer) { g.edges(ref, offer); });
        const auto bytes = detail::RetiredBlocks::minimum_block;
        require(gc.staging().add(detail::allocate_unpooled(bytes), bytes), "staging failed");
        gc.flush();
        if (i % 3 == 0) await_trace(gc);
        const bool soft = i % 2 == 0;
        const auto* result = gc.take(g.heap, soft);
        require(soft || !result, "hard pressure used historical rows");
        if (result) g.compare(*result);
        require(gc.take(g.heap, true) == nullptr, "double or late adoption");
    }
    gc.close();
    require(gc.stats.adopted && gc.stats.started >= gc.stats.adopted, "no worker traversal");
    require(gc.stats.submitted && gc.stats.released == gc.stats.submitted, "release drain");
    gc.close();
}
} // namespace

int main() {
    differential<false>();
    differential<true>();
    sequence_and_alias();
    grown_lists();
    cache();
    fallback_merges_completed_sweep();
    budgets();
    stopped_trace(true);
    stopped_trace(false);
    close_while_tracing();
    wide_row();
    handoff();
}
