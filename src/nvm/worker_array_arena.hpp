#pragma once

#include "heap.hpp"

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
// and the verified NVR inputs. Heap::create copies into its own allocator;
// the worker allocation is never adopted as backing for VM native layouts.
class WorkerArrayArena {
public:
    static constexpr std::size_t max_cells = 16;

    WorkerArrayArena() = default;
    WorkerArrayArena(const WorkerArrayArena&) = delete;
    WorkerArrayArena& operator=(const WorkerArrayArena&) = delete;
    WorkerArrayArena(WorkerArrayArena&&) = delete;
    WorkerArrayArena& operator=(WorkerArrayArena&&) = delete;

    bool allocate(std::uint32_t type, ElementWidth width, std::span<const std::uint64_t> words) {
        if (std::exchange(attempted_, true) || words.empty() || words.size() > max_cells) {
            array_.reset();
            return false;
        }
        auto array = Heap::Builder::collection(EntryKind::Array, type, width);
        array.reserve(words.size());
        for (const auto word : words) array.push(word);
        width_ = width;
        array_ = std::move(array);
        return true;
    }

    std::optional<Heap::Builder> take(std::uint32_t type, ElementWidth width,
                                      std::span<const std::uint64_t> expected) noexcept {
        attempted_ = true;
        auto array = std::exchange(array_, std::nullopt);
        if (!array || array->type() != type || width_ != width ||
            !std::ranges::equal(expected, array->references())) return std::nullopt;
        return array;
    }

private:
    bool attempted_ = false;
    ElementWidth width_ = ElementWidth::W1;
    std::optional<Heap::Builder> array_;
};

} // namespace neura::nvm
