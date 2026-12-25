#pragma once

// Reusable state that at most one request uses at a time (the runner slots of
// docs/runtime/ServerHost.md, "In-process isolation"), and counters, for
// threads that serve requests side by side: a thread finds its own again
// without touching memory that another one writes.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace neura::server {

// Threads share a shard when there are more of them than shards. That costs
// time and nothing else.
inline constexpr std::size_t thread_shards = 16;

inline std::size_t thread_shard() {
    static std::atomic<std::size_t> next{0};
    thread_local const std::size_t mine = next.fetch_add(1, std::memory_order_relaxed) % thread_shards;
    return mine;
}

// Monotonic counters that every request raises. A sum is exact once the
// threads that count are done.
template <std::size_t Count>
class ShardedCounters {
public:
    void add(std::size_t counter) { shards_[thread_shard()].counts[counter].fetch_add(1, std::memory_order_relaxed); }
    std::uint64_t load(std::size_t counter) const {
        std::uint64_t sum = 0;
        for (const auto& shard : shards_) sum += shard.counts[counter].load(std::memory_order_relaxed);
        return sum;
    }

private:
    struct alignas(64) Shard {
        std::array<std::atomic<std::uint64_t>, Count> counts{};
    };
    std::array<Shard, thread_shards> shards_{};
};

// Slots are built when no free one exists, and never otherwise: while callers
// hold a permit from before take() until after give() or discard(), there are
// never more slots than permits.
struct NoSlotPoolProbe {
    static void cell_searched(std::size_t) {}
};

// A test's `Probe` is told of each cell that take() finds empty.
template <typename Slot, typename Probe = NoSlotPoolProbe>
class SlotPool {
public:
    SlotPool() = default;
    SlotPool(const SlotPool&) = delete;
    SlotPool& operator=(const SlotPool&) = delete;
    ~SlotPool() { clear(); }

    // The slot this thread gave back last, whose state is in its processor's
    // caches; else another free one; else a new one.
    std::unique_ptr<Slot> take() {
        if (auto* slot = own().exchange(nullptr, std::memory_order_acquire)) return std::unique_ptr<Slot>(slot);
        {
            std::lock_guard lock(mutex_);
            // give() looks at this after it has filled a cell: a slot that
            // the search below comes too early for is not given back, nor
            // its permit, before the search has ended.
            searching_.store(true, std::memory_order_seq_cst);
            struct Done {
                std::atomic<bool>& searching;
                ~Done() { searching.store(false, std::memory_order_seq_cst); }
            } const done{searching_};
            if (!rest_.empty()) {
                auto slot = std::move(rest_.back());
                rest_.pop_back();
                return slot;
            }
            for (auto& cell : cells_) {
                if (auto* slot = cell.free.exchange(nullptr, std::memory_order_seq_cst)) return std::unique_ptr<Slot>(slot);
                Probe::cell_searched(static_cast<std::size_t>(&cell - cells_.data()));
            }
            rest_.reserve(built_ + 1); // Room for every slot, so give() cannot fail.
            ++built_;
        }
        try {
            return std::make_unique<Slot>();
        } catch (...) {
            discard(nullptr);
            throw;
        }
    }

    void give(std::unique_ptr<Slot> returned) noexcept {
        auto& cell = own();
        Slot* expected = nullptr;
        if (cell.compare_exchange_strong(expected, returned.get(), std::memory_order_seq_cst)) {
            (void)returned.release();
            if (!searching_.load(std::memory_order_seq_cst)) return;
            returned.reset(cell.exchange(nullptr, std::memory_order_seq_cst));
            if (!returned) return; // Found, by the search or by another thread of this shard.
        }
        std::lock_guard lock(mutex_);
        rest_.push_back(std::move(returned));
    }

    // Destroys a slot that is not to be used again.
    void discard(std::unique_ptr<Slot> slot) {
        slot.reset(); // Before the count that stands for it goes down.
        std::lock_guard lock(mutex_);
        --built_;
    }

    struct Count {
        std::size_t built = 0;
        std::size_t free = 0;
    };
    Count count() const {
        std::lock_guard lock(mutex_);
        Count result{built_, rest_.size()};
        for (const auto& cell : cells_) result.free += cell.free.load(std::memory_order_relaxed) != nullptr;
        return result;
    }

    // Destroys the free slots. Not beside another call.
    void clear() {
        std::lock_guard lock(mutex_);
        for (auto& cell : cells_) {
            if (const std::unique_ptr<Slot> slot{cell.free.exchange(nullptr)}) --built_;
        }
        built_ -= rest_.size();
        rest_.clear();
    }

private:
    struct alignas(64) Cell {
        std::atomic<Slot*> free{nullptr};
    };
    std::atomic<Slot*>& own() { return cells_[thread_shard()].free; }

    std::array<Cell, thread_shards> cells_{};
    alignas(64) std::atomic<bool> searching_{false};
    mutable std::mutex mutex_;
    std::vector<std::unique_ptr<Slot>> rest_;
    std::size_t built_ = 0;
};

} // namespace neura::server
