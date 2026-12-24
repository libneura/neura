#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <utility>

#ifndef NEURA_WASM_RUNTIME
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <thread>
#endif

#if defined(__linux__) && !defined(NEURA_WASM_RUNTIME)
#include <sys/mman.h>
#endif

namespace neura::nvm::detail {

// Asks for huge pages for the whole ones in a block of many megabytes, such
// as the buffer of a long text: one fault for 2 MiB instead of 512. Only a
// request, and only for blocks that hold at least one whole huge page, so
// that a smaller list never takes one for a few bytes at its end.
inline void prefer_huge_pages([[maybe_unused]] void* block, [[maybe_unused]] std::size_t bytes) noexcept {
#if defined(__linux__) && !defined(NEURA_WASM_RUNTIME) && defined(MADV_HUGEPAGE)
    constexpr std::uintptr_t page = std::uintptr_t{2} << 20;
    if (bytes < 2 * page) return;
    const auto address = reinterpret_cast<std::uintptr_t>(block);
    const auto first = (address + page - 1) & ~(page - 1);
    const auto last = (address + bytes) & ~(page - 1);
    if (first < last) (void)::madvise(reinterpret_cast<void*>(first), last - first, MADV_HUGEPAGE);
#endif
}

// A heap block that does not come from a size class: from malloc, so that
// one that grows can be reallocated, and back to free. A failure is
// handled as operator new handles it: the new-handler runs (the host's
// exits for want of memory), and with none set std::bad_alloc is thrown.
inline void* allocate_unpooled(std::size_t bytes) {
    for (;;) {
        if (void* block = std::malloc(bytes)) {
            prefer_huge_pages(block, bytes);
            return block;
        }
        auto handler = std::get_new_handler();
        if (!handler) throw std::bad_alloc();
        handler();
    }
}

// Grows or shrinks a block from allocate_unpooled() to `bytes`, keeping
// its contents up to the smaller size. On failure the block is unchanged.
inline void* reallocate_unpooled(void* block, std::size_t bytes) {
    for (;;) {
        if (void* moved = std::realloc(block, bytes)) {
            prefer_huge_pages(moved, bytes);
            return moved;
        }
        auto handler = std::get_new_handler();
        if (!handler) throw std::bad_alloc();
        handler();
    }
}

// A batch owns only detached, individually allocated blocks. It never
// contains entries from a pool, references into a live heap, or cleanup
// callbacks. Destruction is also the synchronous fallback.
class RetiredBlocks {
public:
    static constexpr std::size_t minimum_block = 64 * 1024;
    static constexpr std::size_t maximum_bytes = 2 * 1024 * 1024;

    RetiredBlocks() = default;
    RetiredBlocks(const RetiredBlocks&) = delete;
    RetiredBlocks& operator=(const RetiredBlocks&) = delete;
    ~RetiredBlocks() { release(); }

    [[nodiscard]] bool add(void* block, std::size_t bytes) noexcept {
        if (bytes < minimum_block || bytes > maximum_bytes - bytes_ || count_ == blocks_.size()) return false;
        blocks_[count_++] = block;
        bytes_ += bytes;
        return true;
    }

    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }
    [[nodiscard]] std::size_t bytes() const noexcept { return bytes_; }

    // Both objects are confined to the current thread or protected by the
    // queue lock. The destination receives sole ownership of the blocks.
    void swap(RetiredBlocks& other) noexcept {
        blocks_.swap(other.blocks_);
        std::swap(count_, other.count_);
        std::swap(bytes_, other.bytes_);
    }

    void release() noexcept {
        while (count_ != 0) std::free(std::exchange(blocks_[--count_], nullptr));
        bytes_ = 0;
    }

private:
    std::array<void*, maximum_bytes / minimum_block> blocks_{};
    std::size_t count_ = 0;
    std::size_t bytes_ = 0;
};

#ifndef NEURA_WASM_RUNTIME
// At most one submitted batch at a time, including while it is being
// freed. With the producer's staging batch, extra retained storage is
// bounded by 4 MiB. Never access the heap from the worker.
class SweepReclaimer {
public:
    SweepReclaimer() = default;
    SweepReclaimer(const SweepReclaimer&) = delete;
    SweepReclaimer& operator=(const SweepReclaimer&) = delete;
    ~SweepReclaimer() { (void)close_and_drain(); }

    // Owner teardown only. A completed byte is returned to the matching
    // C++ allocator, not evidence that the allocator reduced process RSS.
    std::size_t close_and_drain() {
        if (!worker_.joinable()) return completed_bytes_;
        {
            std::lock_guard lock(mutex_);
            closing_ = true;
        }
        ready_.notify_one();
        worker_.join();
        return completed_bytes_;
    }

    // Keep small batches across collections. A program that allocates and
    // drops just one large object at a time must not wake a thread for each
    // collection; the staging batch always stays inside its own byte cap.
    RetiredBlocks& staging() noexcept { return staging_; }
    std::size_t flush_ready(bool retain_partial=true) {
        const auto bytes = staging_.bytes();
        if (bytes < RetiredBlocks::maximum_bytes / 2) {
            if (!retain_partial) staging_.release();
            return 0;
        }
        if (submit(staging_)) return bytes;
        staging_.release();
        return 0;
    }

    // Called by the heap owner only. On a busy worker, lack of a thread,
    // or scheduling contention, the producer retains ownership and frees
    // the batch itself without waiting for the worker to catch up.
    bool submit(RetiredBlocks& batch) {
        if (batch.empty() || unavailable_) return false;
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock || occupied_ || closing_) return false;
        // Commit the first batch before the new worker can contend for
        // its queue. Thread creation failure still leaves it with the owner.
        if (!worker_.joinable()) {
            try {
                worker_ = std::thread([this] { drain(); });
            } catch (const std::system_error&) {
                unavailable_ = true;
                return false;
            } catch (const std::bad_alloc&) {
                unavailable_ = true;
                return false;
            }
        }
        batch.swap(pending_);
        occupied_ = true;
        lock.unlock();
        ready_.notify_one();
        return true;
    }

private:
    void drain() {
        RetiredBlocks work;
        std::unique_lock lock(mutex_);
        for (;;) {
            ready_.wait(lock, [&] { return closing_ || occupied_; });
            if (!occupied_) return; // Closing with no outstanding work.
            pending_.swap(work);
            lock.unlock();
            const auto bytes=work.bytes();
            work.release();
            completed_bytes_+=bytes; // Read by the owner only after join.
            lock.lock();
            occupied_ = false;
        }
    }

    RetiredBlocks staging_; // Mutator only; destructor frees the final partial batch.
    std::mutex mutex_;
    std::condition_variable ready_;
    RetiredBlocks pending_;
    bool occupied_ = false;
    bool closing_ = false;
    bool unavailable_ = false; // Only read and written by the producer.
    std::size_t completed_bytes_=0;
    std::thread worker_;
};
#endif

} // namespace neura::nvm::detail
