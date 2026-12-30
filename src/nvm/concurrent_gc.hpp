#pragma once

#ifndef NEURA_WASM_RUNTIME
#include "heap.hpp"
#include "tier1.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <ctime>
#include <new>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace neura::nvm::detail {

// An incremental copy of a bounded cohort. Rows need not all describe the
// same instant. Each row describes one version of one handle. A write after
// its capture invalidates that row, and a handle can never be resurrected.
// The helper has no path from any of these records to a Heap or a State.
class TraceForest {
    using Id = std::uint64_t;
    using Index = std::uint32_t;
    static constexpr Index absent = UINT32_MAX;
    struct Row {
        Id id;
        Index begin, end, preorder = absent;
    };
    struct Step {
        Index row, after;
    };
    std::vector<Row> rows_;
    std::vector<Id> edges_, roots_;
    std::vector<Step> order_;
    Id cursor_ = 0, frontier_ = 0, storage_revision_ = 0;

    Index lookup(Id id) const noexcept {
        if (rows_.empty() || id < rows_.front().id || id > rows_.back().id) return absent;
        const auto offset = id - rows_.front().id;
        if (offset < rows_.size() && rows_[offset].id == id) return static_cast<Index>(offset);
        const auto at = std::lower_bound(rows_.begin(), rows_.end(), id,
            [](const Row& row, Id key) { return row.id < key; });
        return at != rows_.end() && at->id == id ? static_cast<Index>(at - rows_.begin()) : absent;
    }

public:
    static constexpr Index max_rows = 65536, max_edges = 262144, max_roots = 16384;
    static constexpr Index slice_rows = 64, slice_edges = 2048;
    enum class Capture { More, Ready, Cancel };

    void begin(const Heap& heap) {
        rows_.clear();
        edges_.clear();
        roots_.clear();
        order_.clear();
        cursor_ = 0;
        frontier_ = heap.last_handle();
        storage_revision_ = heap.storage_revision();
    }

    bool compatible(const Heap& heap) const noexcept {
        return heap.storage_revision() == storage_revision_;
    }

    // Copy a small amount of work per allocation. A very wide row can be
    // left entirely to the owner. Never publish a partial set of successors.
    template<class Edges>
    Capture capture(Heap& heap, const Edges& edges) {
        if (!compatible(heap)) return Capture::Cancel;
        Index visits = 0;
        for (Index i = 0; i < slice_rows; ++i) {
            if (rows_.size() == max_rows || edges_.size() == max_edges) return Capture::Ready;
            const auto id = heap.next_live(cursor_);
            if (!id || id > frontier_) return Capture::Ready;
            cursor_ = id;
            const auto ref = heap.find(id);
            const auto begin = static_cast<Index>(edges_.size());
            // Skip very large layouts without even scanning the mask of
            // uninitialized fields. Leaf buffers have no typed lanes.
            // Names for a shared backing have distinct marks. Never
            // clear a shared version bit or infer one name from another.
            if (heap.has_published_storage(ref) || (!heap.leaf(ref) && heap.length(ref) > slice_edges)) continue;
            struct WideRow {};
            try {
                edges(ref, [&](Id child) {
                    if (++visits > slice_edges || edges_.size() == max_edges) throw WideRow{};
                    if (child) edges_.push_back(child);
                });
            } catch (const WideRow&) {
                edges_.resize(begin);
                return Capture::More;
            }
            rows_.push_back({id, begin, static_cast<Index>(edges_.size())});
            heap.clear_gc_dirty(ref);
            if (visits >= slice_edges) return Capture::More;
        }
        return Capture::More;
    }

    template<class Roots>
    bool seed(const Roots& roots) {
        if (rows_.empty()) return false;
        struct ExcessRoots {};
        try {
            roots([&](Id id) {
                if (!id) return;
                if (roots_.size() == max_roots) throw ExcessRoots{};
                roots_.push_back(id);
            });
        } catch (const ExcessRoots&) { return false; }
        return !roots_.empty();
    }

    // Helper only. Encode every discovery edge by putting its target's
    // subtree immediately after the parent or preceding sibling. Keep the
    // remaining edges (including edges out of the cohort) in the row. Do
    // not discard back edges: a new root can enter a cycle at any point.
    // `stop` is asked once in slice_rows steps, each of which follows an edge
    // or finishes a row: a chain finishes none before its end. True leaves a
    // forest that must not be applied, and the result is false.
    template<class Stop>
    bool trace(const Stop& stop) {
        struct Frame { Index row, next, keep; };
        std::vector<Frame> stack;
        Index steps = 0;
        const auto discover = [&](Id id) {
            const auto at = lookup(id);
            if (at == absent || rows_[at].preorder != absent) return false;
            auto& row = rows_[at];
            row.preorder = static_cast<Index>(order_.size());
            order_.push_back({at, absent});
            stack.push_back({at, row.begin, row.begin});
            return true;
        };
        for (auto id : roots_) {
            if (!discover(id)) continue;
            while (!stack.empty()) {
                if (++steps % slice_rows == 0 && stop()) return false;
                auto& frame = stack.back();
                auto& row = rows_[frame.row];
                if (frame.next == row.end) {
                    row.end = frame.keep;
                    order_[row.preorder].after = static_cast<Index>(order_.size());
                    stack.pop_back();
                    continue;
                }
                const auto edge = edges_[frame.next++];
                // A successful discovery can reallocate stack.
                if (!discover(edge)) edges_[frame.keep++] = edge;
            }
        }
        return true;
    }

    void trace() { trace([] { return false; }); }

    std::size_t size() const noexcept { return order_.size(); }

    // Owner only, at the real soft cut. Fresh roots and cross edges enter
    // the forest at arbitrary nodes. A clean entry proves all its direct
    // discovery edges. Skip the whole subtree at a tombstone, a duplicate
    // or a dirty row. Other paths into that subtree remain admissible.
    // A live dirty or uncopied entry gets the ordinary *current* visitor.
    // The scheduler's mutable side tables are always read at this cut.
    template<bool PageMarks = false, class Roots, class Edges, class Scheduler, class HasResource>
    std::size_t apply(Heap& heap, const Roots& roots, const Edges& edges, const Scheduler& scheduler,
                      const HasResource& resource, std::vector<Id>& pending, bool sequences_changed = false) const {
        const auto dirty = [&](Heap::Ref ref) {
            if (heap.gc_dirty(ref)) return true;
            if (!sequences_changed) return false;
            const auto kind = heap.kind(ref);
            return kind == EntryKind::Array || kind == EntryKind::List;
        };
        const auto mark = [&](Id id, Heap::Ref ref) {
            if constexpr (PageMarks) return heap.mark_page(id);
            else return heap.mark(id, ref);
        };
        std::size_t reused = 0;
        const auto enqueue = [&](Id id) {
            if (!id) return;
            const auto ref = heap.find(id);
            if (ref && mark(id, ref) && (!heap.leaf(ref) || resource(id))) pending.push_back(id);
        };
        roots(enqueue);
        while (!pending.empty()) {
            const auto id = pending.back();
            pending.pop_back();
            const auto ref = heap.find(id);
            const auto at = lookup(id);
            if (at == absent || rows_[at].preorder == absent || dirty(ref)) {
                edges(ref, enqueue);
                scheduler(id, enqueue);
                continue;
            }
            const auto first = rows_[at].preorder;
            const auto end = order_[first].after;
            for (auto i = first; i < end;) {
                const auto& step = order_[i];
                const auto& row = rows_[step.row];
                const auto item = heap.find(row.id);
                if (i != first && (!item || !mark(row.id, item))) {
                    i = step.after;
                    continue;
                }
                scheduler(row.id, enqueue);
                if (dirty(item)) {
                    edges(item, enqueue);
                    i = step.after;
                    continue;
                }
                ++reused;
                for (auto j = row.begin; j < row.end; ++j) enqueue(edges_[j]);
                ++i;
            }
        }
        return reused;
    }
};

// A single lazy worker services independent slots. Only the owner sets work
// bits, only the worker clears them. The release/acquire handoff transfers
// exclusive access to the corresponding slot, including on shutdown.
class ConcurrentGC {
    enum : unsigned { Trace = 1, Release = 2, Reserve = 4, Close = 8, Sweep = 16 };
    std::atomic<unsigned> jobs_{0};
    std::thread worker_;
    TraceForest forest_;
    RetiredBlocks retiring_, detached_;
    Heap::ChunkReserve reserve_;
    Heap::SweepBatch pages_;
    bool pending_sweep_ = false;
    bool traced_ = false;
    bool unavailable_ = false, copying_ = false, submitted_ = false, attempted_ = false;
    bool reserve_pending_ = false;
    unsigned cooldown_ = 0, cached_cuts_ = 0, late_delay_ = 0;
    bool rearmed_ = false, fresh_ = false;
    std::uint8_t sequence_write_ = 0; // Owner only, also set by native stores.

    static std::uint64_t thread_time() noexcept {
#if defined(CLOCK_THREAD_CPUTIME_ID)
        timespec now{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now) == 0)
            return static_cast<std::uint64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
#endif
        return 0;
    }

    void run() {
        const auto start = thread_time();
        for (;;) {
            const auto work = jobs_.load(std::memory_order_acquire);
            if (!work) {
                jobs_.wait(0, std::memory_order_acquire);
                continue;
            }
            if (work & Sweep) {
                stats.swept_pages += pages_.pages();
                stats.reclaimed += pages_.handles();
                pages_.sweep();
                jobs_.fetch_and(~Sweep, std::memory_order_release);
            }
            if (work & Release) {
                stats.released += detached_.bytes();
                detached_.release();
                jobs_.fetch_and(~Release, std::memory_order_release);
            }
            if (work & Trace) {
                try {
                    // The end of the execution waits for this thread, and
                    // nothing takes a trace after it.
                    traced_ = forest_.trace([this] { return busy(Close); }) && forest_.size() != 0;
                } catch (const std::bad_alloc&) { traced_ = false; }
                jobs_.fetch_and(~Trace, std::memory_order_release);
            }
            if (work & Reserve) {
                reserve_ = Heap::make_chunk_reserve();
                jobs_.fetch_and(~Reserve, std::memory_order_release);
            }
            if (work & Close) break;
        }
        const auto stop = thread_time();
        stats.cpu_ns = stop >= start ? stop - start : 0;
    }

    bool available() {
        if (worker_.joinable()) return true;
        if (!unavailable_) {
            try {
                worker_ = std::thread([this] { run(); });
                return true;
            } catch (const std::bad_alloc&) {
            } catch (const std::system_error&) {}
            unavailable_ = true;
        }
        return false;
    }

    void send(unsigned work) {
        jobs_.fetch_or(work, std::memory_order_release);
        jobs_.notify_one();
    }
    bool busy(unsigned work) const { return (jobs_.load(std::memory_order_acquire) & work) != 0; }

public:
    TierTimes::ConcurrentStats stats;
    ~ConcurrentGC() { close(); }

    void close() {
        if (worker_.joinable()) {
            send(Close);
            worker_.join();
        }
        unavailable_ = true;
    }

    bool tracing() const noexcept { return busy(Trace); }
    bool copying() const noexcept { return copying_; }
    bool resting() const noexcept { return cooldown_ || unavailable_; }
    std::uint8_t* sequence_barrier() noexcept { return &sequence_write_; }

    // A completed forest is also a valid index for later cuts until we
    // clear dirty bits for another capture. Reuse only productive forests
    // for a short window, and back off if the owner ends up doing the work.
    void applied(std::size_t clean) {
        stats.reused += clean;
        if (clean < 32) {
            cached_cuts_ = 0;
            cooldown_ = 7;
        } else if (clean * 2 < forest_.size()) {
            cached_cuts_ = 0;
        } else if (fresh_) {
            cached_cuts_ = 7;
        }
    }

    void refill(Heap& heap) {
        if (reserve_pending_) {
            if (busy(Reserve)) return;
            heap.publish_chunk_reserve(std::move(reserve_));
            reserve_pending_ = false;
        }
        if (heap.needs_chunk_reserve() && available()) {
            reserve_pending_ = true;
            send(Reserve);
        }
    }

    template<class Roots, class Edges>
    void advance(Heap& heap, const Roots& roots, const Edges& edges) {
        if (attempted_ || cooldown_ || unavailable_) return;
        if (cached_cuts_) {
            rearmed_ = attempted_ = true;
            return;
        }
        if (!copying_) {
            if (tracing()) return;
            sequence_write_ = 0;
            forest_.begin(heap);
            copying_ = true;
        }
        try {
            const auto progress = forest_.capture(heap, edges);
            if (progress == TraceForest::Capture::More) return;
            copying_ = false;
            attempted_ = true;
            if (progress == TraceForest::Capture::Ready && forest_.seed(roots) && available()) {
                submitted_ = true;
                ++stats.started;
                send(Trace);
            }
        } catch (const std::bad_alloc&) {
            copying_ = false;
            attempted_ = true;
            cooldown_ = 8;
        }
    }

    // Called for every collection, including forced collections. Never
    // recycle a packet still being traced or accept it at a later cut.
    const TraceForest* take(Heap& heap, bool eligible, bool automatic = false) {
        // Reclaim completed chains even if this and all later cuts fall
        // back to serial marking. A busy sweep keeps exclusive ownership.
        if (pending_sweep_ && !busy(Sweep)) {
            pages_.merge(heap);
            pending_sweep_ = false;
        }
        fresh_ = false;
        if (cooldown_) --cooldown_;
        copying_ = attempted_ = false;
        if (std::exchange(rearmed_, false) && eligible && forest_.compatible(heap)) {
            ++stats.cached;
            --cached_cuts_;
            return &forest_;
        }
        cached_cuts_ = 0;
        if (std::exchange(submitted_, false)) {
            if (tracing()) {
                // On a contended CPU, repeated missed windows are evidence
                // for serial execution. Auto retries after 1, 3, 7, ... cuts.
                if (automatic) late_delay_ = std::min(127u, late_delay_ * 2 + 1);
                cooldown_ = automatic ? late_delay_ : 1;
            } else if (eligible && traced_ && forest_.compatible(heap)) {
                late_delay_ = 0;
                fresh_ = true;
                ++stats.adopted;
                return &forest_;
            }
        }
        ++stats.fallback;
        return nullptr;
    }

    bool running() const noexcept { return worker_.joinable(); }

    // take() already polled completion at this cut. If the sweep was
    // still busy, keep the ordinary mark plane until the next cut.
    bool can_sweep(const Heap& heap) const noexcept {
        return running() && !pending_sweep_ && !heap.has_storage_aliases();
    }

    std::uint64_t sweep(Heap& heap) noexcept {
        const auto credit = heap.sweep_pages(pages_);
        if (pages_.pages()) {
            stats.submitted_pages += pages_.pages();
            stats.credited += pages_.cells();
            pending_sweep_ = true;
            send(Sweep);
        }
        return credit;
    }

    RetiredBlocks& staging() noexcept { return retiring_; }
    std::size_t flush() {
        const auto bytes = retiring_.bytes();
        if (bytes && !busy(Release) && available()) {
            detached_.swap(retiring_);
            stats.submitted += bytes;
            send(Release);
            return bytes;
        }
        retiring_.release();
        return 0;
    }
};
} // namespace neura::nvm::detail
#endif
