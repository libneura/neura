#pragma once

#include <array>
#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace neura::nvm {

struct TaskKey {
    std::uint32_t slot = 0;
    std::uint64_t generation = 0;

    bool valid() const noexcept { return generation != 0; }
    auto operator<=>(const TaskKey&) const = default;
};

// Deterministic task identity derived solely from structural parent/spawn-ordinal/depth.
// Independent of worker thread scheduling, slot reuse, or OS thread IDs.
struct LogicalTaskId {
    std::uint64_t canonical = 0;
    std::uint64_t parent_canonical = 0;
    std::uint32_t spawn_ordinal = 0;
    std::uint32_t depth = 0;

    static constexpr LogicalTaskId root() noexcept {
        return LogicalTaskId{1, 0, 0, 0};
    }

    static constexpr LogicalTaskId derive_child(const LogicalTaskId& parent,
                                                std::uint32_t ordinal) noexcept {
        // SplitMix64 mixing over domain-separated tuple (parent.canonical, ordinal, depth + 1).
        std::uint64_t x = parent.canonical ^ 0x9E3779B97F4A7C15ULL;
        x ^= (static_cast<std::uint64_t>(ordinal) + 1ULL) * 0xBF58476D1CE4E5B9ULL;
        x ^= static_cast<std::uint64_t>(parent.depth + 1U) * 0x94D049BB133111EBULL;
        x = (x ^ (x >> 30U)) * 0xBF58476D1CE4E5B9ULL;
        x = (x ^ (x >> 27U)) * 0x94D049BB133111EBULL;
        x = x ^ (x >> 31U);
        if (x == 0 || x == 1) {
            x ^= 0x517CC1B727220A95ULL;
        }
        return LogicalTaskId{x, parent.canonical, ordinal, parent.depth + 1U};
    }

    bool valid() const noexcept { return canonical != 0; }
    auto operator<=>(const LogicalTaskId&) const = default;
};

// Generation-tagged chunked slab providing pointer-stable, ABA-safe task storage.
// Chunks never move once allocated, enabling lock-free pin(TaskKey) lookups.
template <typename T, std::size_t ChunkSize = 256, std::size_t MaxChunks = 4096>
class TaskSlab {
    static_assert(ChunkSize > 0, "ChunkSize must be non-zero");
    static_assert(MaxChunks > 0, "MaxChunks must be non-zero");

    static constexpr std::uint64_t kLiveBit = 1ULL << 63U;
    static constexpr std::uint64_t kPinMask = ~kLiveBit;

    struct alignas(64) Slot {
        std::atomic<std::uint64_t> generation{0};
        std::atomic<std::uint64_t> pin_state{0};
        alignas(T) std::byte storage[sizeof(T)]{};

        T* ptr() noexcept { return std::launder(reinterpret_cast<T*>(storage)); }
        const T* ptr() const noexcept { return std::launder(reinterpret_cast<const T*>(storage)); }
    };

    struct Chunk {
        std::array<Slot, ChunkSize> slots;
    };

    struct FreeEntry {
        std::uint32_t slot = 0;
        std::uint64_t next_generation = 1;
    };

public:
    static constexpr std::size_t max_capacity = ChunkSize * MaxChunks;

    class Pin {
    public:
        Pin() = default;
        ~Pin() { release(); }

        Pin(const Pin&) = delete;
        Pin& operator=(const Pin&) = delete;

        Pin(Pin&& other) noexcept : slot_(other.slot_), key_(other.key_) {
            other.slot_ = nullptr;
            other.key_ = {};
        }

        Pin& operator=(Pin&& other) noexcept {
            if (this != &other) {
                release();
                slot_ = other.slot_;
                key_ = other.key_;
                other.slot_ = nullptr;
                other.key_ = {};
            }
            return *this;
        }

        explicit operator bool() const noexcept { return slot_ != nullptr; }
        TaskKey key() const noexcept { return key_; }
        T* get() const noexcept { return slot_ ? slot_->ptr() : nullptr; }
        T& operator*() const noexcept { return *get(); }
        T* operator->() const noexcept { return get(); }

        void reset() noexcept { release(); }

    private:
        friend class TaskSlab;
        Pin(Slot* slot, TaskKey key) noexcept : slot_(slot), key_(key) {}

        void release() noexcept {
            if (slot_) {
                slot_->pin_state.fetch_sub(1ULL, std::memory_order_release);
                slot_ = nullptr;
                key_ = {};
            }
        }

        Slot* slot_ = nullptr;
        TaskKey key_{};
    };

    TaskSlab() = default;

    ~TaskSlab() {
        const std::size_t total = allocated_slots_.load(std::memory_order_acquire);
        for (std::size_t idx = 0; idx < total; ++idx) {
            Slot* s = slot_at(static_cast<std::uint32_t>(idx));
            if (s && (s->pin_state.load(std::memory_order_acquire) & kLiveBit) != 0) {
                std::destroy_at(s->ptr());
                s->pin_state.store(0, std::memory_order_release);
            }
        }
        for (auto& chunk_ptr : chunks_) {
            Chunk* chunk = chunk_ptr.load(std::memory_order_acquire);
            delete chunk;
            chunk_ptr.store(nullptr, std::memory_order_relaxed);
        }
    }

    TaskSlab(const TaskSlab&) = delete;
    TaskSlab& operator=(const TaskSlab&) = delete;

    template <typename... Args>
    std::optional<Pin> allocate(Args&&... args) {
        Slot* slot = nullptr;
        std::uint32_t slot_index = 0;
        std::uint64_t generation = 1;

        {
            std::lock_guard<std::mutex> lock(alloc_mutex_);
            if (!free_list_.empty()) {
                const FreeEntry entry = free_list_.back();
                free_list_.pop_back();
                slot_index = entry.slot;
                generation = entry.next_generation;
                slot = slot_at(slot_index);
            } else {
                const std::size_t total = allocated_slots_.load(std::memory_order_relaxed);
                if (total >= max_capacity) {
                    return std::nullopt;
                }
                const std::size_t chunk_idx = total / ChunkSize;
                const std::size_t offset = total % ChunkSize;
                Chunk* chunk = chunks_[chunk_idx].load(std::memory_order_relaxed);
                if (!chunk) {
                    chunk = new Chunk();
                    chunks_[chunk_idx].store(chunk, std::memory_order_release);
                }
                slot = &chunk->slots[offset];
                slot_index = static_cast<std::uint32_t>(total);
                generation = 1;
                allocated_slots_.store(total + 1, std::memory_order_release);
            }
        }

        // Construct before publishing LIVE bit and generation.
        std::construct_at(slot->ptr(), std::forward<Args>(args)...);
        slot->generation.store(generation, std::memory_order_release);
        // Caller receives ownership of 1 initial pin reference.
        slot->pin_state.store(kLiveBit | 1ULL, std::memory_order_release);
        live_count_.fetch_add(1, std::memory_order_relaxed);

        return Pin(slot, TaskKey{slot_index, generation});
    }

    Pin pin(TaskKey key) const noexcept {
        if (!key.valid()) {
            return {};
        }
        const std::size_t total = allocated_slots_.load(std::memory_order_acquire);
        if (key.slot >= total) {
            return {};
        }
        Slot* s = const_cast<Slot*>(slot_at(key.slot));
        if (!s) {
            return {};
        }

        std::uint64_t cur = s->pin_state.load(std::memory_order_acquire);
        while ((cur & kLiveBit) != 0) {
            if (s->generation.load(std::memory_order_acquire) != key.generation) {
                return {};
            }
            if (s->pin_state.compare_exchange_weak(cur, cur + 1ULL,
                                                   std::memory_order_acquire,
                                                   std::memory_order_relaxed)) {
                // Re-verify generation after holding a temporary pin to eliminate ABA races.
                if (s->generation.load(std::memory_order_acquire) != key.generation) {
                    s->pin_state.fetch_sub(1ULL, std::memory_order_release);
                    return {};
                }
                return Pin(s, key);
            }
        }
        return {};
    }

    // Retires the slot identified by `key`. Caller must NOT currently hold a Pin to `key`.
    bool retire(TaskKey key) noexcept {
        Pin guard = pin(key);
        if (!guard) {
            return false;
        }
        return retire(std::move(guard));
    }

    // Retires the slot using caller's sole or active Pin (consumes `caller_pin`).
    bool retire(Pin caller_pin) noexcept {
        if (!caller_pin) {
            return false;
        }
        Slot* s = caller_pin.slot_;
        const TaskKey key = caller_pin.key_;

        std::uint64_t cur = s->pin_state.load(std::memory_order_acquire);
        while ((cur & kLiveBit) != 0) {
            if (s->pin_state.compare_exchange_weak(cur, cur & kPinMask,
                                                   std::memory_order_acq_rel,
                                                   std::memory_order_relaxed)) {
                // Wait until all other external pins release (only caller_pin holds count == 1).
                while ((s->pin_state.load(std::memory_order_acquire) & kPinMask) > 1ULL) {
                    std::this_thread::yield();
                }

                std::destroy_at(s->ptr());
                s->pin_state.store(0, std::memory_order_release);
                caller_pin.slot_ = nullptr;
                caller_pin.key_ = {};
                live_count_.fetch_sub(1, std::memory_order_relaxed);

                if (key.generation == std::numeric_limits<std::uint64_t>::max()) {
                    exhausted_slots_.fetch_add(1, std::memory_order_relaxed);
                } else {
                    const std::uint64_t next_gen = key.generation + 1ULL;
                    s->generation.store(next_gen, std::memory_order_release);
                    std::lock_guard<std::mutex> lock(alloc_mutex_);
                    free_list_.push_back(FreeEntry{key.slot, next_gen});
                }
                return true;
            }
        }
        return false;
    }

    template <typename Fn>
    void for_each_live(Fn&& fn) const {
        const std::size_t total = allocated_slots_.load(std::memory_order_acquire);
        for (std::size_t idx = 0; idx < total; ++idx) {
            const Slot* s = slot_at(static_cast<std::uint32_t>(idx));
            if (!s) {
                continue;
            }
            const std::uint64_t gen = s->generation.load(std::memory_order_acquire);
            if (gen == 0 || (s->pin_state.load(std::memory_order_acquire) & kLiveBit) == 0) {
                continue;
            }
            if (auto pinned = pin(TaskKey{static_cast<std::uint32_t>(idx), gen})) {
                fn(pinned.key(), *pinned);
            }
        }
    }

    std::size_t live_count() const noexcept { return live_count_.load(std::memory_order_relaxed); }
    std::size_t allocated_slots() const noexcept { return allocated_slots_.load(std::memory_order_acquire); }
    std::size_t exhausted_slots() const noexcept { return exhausted_slots_.load(std::memory_order_relaxed); }

private:
    Slot* slot_at(std::uint32_t idx) noexcept {
        const std::size_t chunk_idx = idx / ChunkSize;
        if (chunk_idx >= MaxChunks) {
            return nullptr;
        }
        Chunk* chunk = chunks_[chunk_idx].load(std::memory_order_acquire);
        return chunk ? &chunk->slots[idx % ChunkSize] : nullptr;
    }

    const Slot* slot_at(std::uint32_t idx) const noexcept {
        const std::size_t chunk_idx = idx / ChunkSize;
        if (chunk_idx >= MaxChunks) {
            return nullptr;
        }
        const Chunk* chunk = chunks_[chunk_idx].load(std::memory_order_acquire);
        return chunk ? &chunk->slots[idx % ChunkSize] : nullptr;
    }

    std::array<std::atomic<Chunk*>, MaxChunks> chunks_{};
    std::atomic<std::size_t> allocated_slots_{0};
    std::atomic<std::size_t> live_count_{0};
    std::atomic<std::size_t> exhausted_slots_{0};
    std::mutex alloc_mutex_;
    std::vector<FreeEntry> free_list_;
};

} // namespace neura::nvm
