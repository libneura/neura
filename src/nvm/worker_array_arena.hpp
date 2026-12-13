#pragma once

#include "heap.hpp"
#include "parallel_workers.hpp"

#include <algorithm>
#include <optional>
#include <span>
#include <utility>

namespace neura::nvm {

// A one-entry, task-extent arena for a pointer-free integer array. The array
// is allocated and initialized using the same unpublished representation as
// a normal NVM allocation, but on the detached worker. This arena is not a
// Heap and has no operation for creating, looking up or retaining a handle.
// Its entire lifetime contributes zero managed roots.
//
// The queue transfers exclusive ownership from worker to authority. Only the
// authority can take a builder, after revalidating the current task's region
// and the verified NVR inputs. Only exact W8 storage may transfer directly;
// narrower storage uses the existing Builder to preserve packing and widening.
class WorkerArrayArena {
public:
    static constexpr std::size_t max_cells = Heap::FinalizedWideArray::max_cells;

    WorkerArrayArena() = default;
    WorkerArrayArena(const WorkerArrayArena&) = delete;
    WorkerArrayArena& operator=(const WorkerArrayArena&) = delete;
    WorkerArrayArena(WorkerArrayArena&&) = delete;
    WorkerArrayArena& operator=(WorkerArrayArena&&) = delete;

    bool allocate(std::uint32_t type, ElementWidth width, std::span<const std::uint64_t> words) {
        if (std::exchange(attempted_, true) || words.empty() || words.size() > max_cells) {
            array_.reset();
            wide_.reset();
            return false;
        }
        if (width == ElementWidth::W8) {
            wide_ = Heap::FinalizedWideArray::build(type, words);
            return wide_.has_value();
        }
        auto array = Heap::Builder::collection(EntryKind::Array, type, width);
        array.reserve(words.size());
        for (const auto word : words) array.push(word);
        width_ = width;
        array_ = std::move(array);
        return true;
    }

    // Draft state contains only private untraced scalar storage. Call only
    // while this payload is owned through the scheduler's strict Claim; the
    // queue establishes publication and excludes concurrent callers. The
    // second guard ties mutation to that exact tenure, not to a worker index.
    bool begin_wide(const ParallelWorkers::Claim& claim, std::uint32_t type, std::size_t count) {
        if (std::exchange(attempted_, true) || count == 0 || count > max_cells) return false;
        draft_ = Draft{claim, type, count, std::make_unique_for_overwrite<std::uint64_t[]>(count)};
        return true;
    }

    bool write_wide(const ParallelWorkers::Claim& claim, std::size_t index, std::uint64_t value) noexcept {
        if (!draft_ || draft_->yielded || draft_->claim != claim ||
            index != draft_->initialized || index >= draft_->count) return false;
        draft_->data[index] = value;
        ++draft_->initialized;
        return true;
    }

    bool yield_wide(const ParallelWorkers::Claim& claim) noexcept {
        if (!draft_ || draft_->yielded || draft_->claim != claim || draft_->initialized == 0 ||
            draft_->initialized == draft_->count) return false;
        draft_->yielded = true;
        return true;
    }

    bool resume_wide(const ParallelWorkers::Claim& claim) noexcept {
        if (!draft_ || !draft_->yielded || !claim.immediately_after(draft_->claim)) return false;
        draft_->claim = claim;
        draft_->yielded = false;
        resumed_ = true;
        return true;
    }

    bool seal_wide(const ParallelWorkers::Claim& claim) noexcept {
        if (!draft_ || draft_->yielded || draft_->claim != claim || draft_->initialized != draft_->count)
            return false;
        wide_ = Heap::FinalizedWideArray(draft_->type, draft_->count, std::move(draft_->data));
        draft_.reset();
        return true;
    }

    bool awaiting_wide_resume() const noexcept { return draft_ && draft_->yielded; }
    bool resumed_wide() const noexcept { return resumed_; }

    std::optional<Heap::Builder> take(std::uint32_t type, ElementWidth width,
                                      std::span<const std::uint64_t> expected) noexcept {
        attempted_ = true;
        draft_.reset();
        auto array = std::exchange(array_, std::nullopt);
        wide_.reset();
        if (!array || array->type() != type || width_ != width ||
            !std::ranges::equal(expected, array->references())) return std::nullopt;
        return array;
    }

    std::optional<Heap::FinalizedWideArray> take_wide(std::uint32_t type,
                                                     std::span<const std::uint64_t> expected) noexcept {
        attempted_ = true;
        draft_.reset();
        auto wide = std::exchange(wide_, std::nullopt);
        array_.reset();
        if (!wide || wide->type() != type || !std::ranges::equal(expected, wide->words())) return std::nullopt;
        return wide;
    }

private:
    struct Draft {
        ParallelWorkers::Claim claim;
        std::uint32_t type;
        std::size_t count;
        std::unique_ptr<std::uint64_t[]> data;
        bool yielded = false;
        std::size_t initialized = 0;
    };
    bool attempted_ = false;
    bool resumed_ = false;
    std::optional<Draft> draft_;
    ElementWidth width_ = ElementWidth::W1;
    std::optional<Heap::Builder> array_;
    std::optional<Heap::FinalizedWideArray> wide_;
};

} // namespace neura::nvm
