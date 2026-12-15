#pragma once

#include "nvm/heap.hpp"
#include "nvm/scheduler_config.hpp"
#include "nvm/task_slab.hpp"
#include "nvr/image.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_set>
#include <vector>

namespace neura::nvm {

enum class RegionOwnership : std::uint8_t {
    Free = 0,
    TaskPrivate = 1,
    Shared = 2,
};

struct OwnershipEntry {
    RegionOwnership state = RegionOwnership::Free;
    std::uint32_t owner_slot = 0;
    std::uint64_t owner_generation = 0;
    bool has_external_ref = false;
    bool nvr_region_pinned = false;
    bool soft_cell = false;
};

// Task-exclusive list of allocations owned by a single task until promoted to
// Shared on a publication boundary or bulk-reclaimed on task termination.
struct TaskPrivateSet {
    std::vector<std::uint64_t> handles;

    void add(std::uint64_t handle) {
        if (handle != 0) {
            handles.push_back(handle);
        }
    }

    void clear() noexcept {
        handles.clear();
    }
};

// Stage H2 per-task private allocation ownership table with transitive publication
// barrier and deterministic bulk reclamation.
// Callers manipulate RegionTracker while holding `heap_mutex_` (Level 5) or at a
// stop-the-world safepoint; internally a paged table avoids linear scans on lookup.
class RegionTracker {
    static constexpr std::size_t kPageBits = 12;
    static constexpr std::size_t kPageSize = 1ULL << kPageBits;
    static constexpr std::size_t kPageMask = kPageSize - 1;

    struct Page {
        OwnershipEntry entries[kPageSize]{};
    };

public:
    explicit RegionTracker(SchedulerMetrics* metrics = nullptr)
        : metrics_(metrics) {}

    RegionTracker(const RegionTracker&) = delete;
    RegionTracker& operator=(const RegionTracker&) = delete;

    void register_private(std::uint64_t handle, TaskKey owner, TaskPrivateSet& private_set) {
        if (handle == 0) {
            return;
        }
        OwnershipEntry& e = ensure_entry(handle);
        e.state = RegionOwnership::TaskPrivate;
        e.owner_slot = owner.slot;
        e.owner_generation = owner.generation;
        e.has_external_ref = false;
        e.nvr_region_pinned = false;
        e.soft_cell = false;
        private_set.add(handle);
        if (metrics_) {
            metrics_->inc_region_private_allocs();
        }
    }

    void register_shared(std::uint64_t handle) {
        if (handle == 0) {
            return;
        }
        OwnershipEntry& e = ensure_entry(handle);
        e.state = RegionOwnership::Shared;
        e.owner_slot = 0;
        e.owner_generation = 0;
    }

    void mark_external_ref(std::uint64_t handle, bool value = true) {
        if (handle == 0) {
            return;
        }
        ensure_entry(handle).has_external_ref = value;
    }

    void mark_nvr_region(std::uint64_t handle, bool value = true) {
        if (handle == 0) {
            return;
        }
        ensure_entry(handle).nvr_region_pinned = value;
    }

    void mark_soft_cell(std::uint64_t handle, bool value = true) {
        if (handle == 0) {
            return;
        }
        ensure_entry(handle).soft_cell = value;
    }

    OwnershipEntry lookup(std::uint64_t handle) const noexcept {
        if (handle == 0) {
            return {};
        }
        const std::size_t page_idx = static_cast<std::size_t>(handle >> kPageBits);
        if (page_idx >= pages_.size() || !pages_[page_idx]) {
            return {};
        }
        return pages_[page_idx]->entries[static_cast<std::size_t>(handle & kPageMask)];
    }

    bool is_shared(std::uint64_t handle) const noexcept {
        return lookup(handle).state == RegionOwnership::Shared;
    }

    bool is_private_to(std::uint64_t handle, TaskKey owner) const noexcept {
        const OwnershipEntry e = lookup(handle);
        return e.state == RegionOwnership::TaskPrivate &&
               e.owner_slot == owner.slot &&
               e.owner_generation == owner.generation;
    }

    // Publication barrier: transitively promotes `root_handle` and all reachable
    // child handles in `heap` from TaskPrivate -> Shared. Must be called under `heap_mutex_`.
    std::size_t publish_graph(const nvr::Image& image,
                              const Heap& heap,
                              std::uint64_t root_handle) {
        if (root_handle == 0) {
            return 0;
        }
        std::size_t promoted = 0;
        std::deque<std::uint64_t> worklist;
        std::unordered_set<std::uint64_t> visited;

        const auto enqueue = [&](std::uint64_t h) {
            if (h == 0) {
                return;
            }
            OwnershipEntry* e = find_entry_mut(h);
            if (!e) {
                OwnershipEntry& created = ensure_entry(h);
                created.state = RegionOwnership::Shared;
                if (visited.insert(h).second) {
                    worklist.push_back(h);
                }
                return;
            }
            if (e->state == RegionOwnership::TaskPrivate) {
                e->state = RegionOwnership::Shared;
                e->owner_slot = 0;
                e->owner_generation = 0;
                ++promoted;
                if (visited.insert(h).second) {
                    worklist.push_back(h);
                }
            } else if (e->state == RegionOwnership::Free) {
                e->state = RegionOwnership::Shared;
            }
        };

        enqueue(root_handle);

        while (!worklist.empty()) {
            const std::uint64_t h = worklist.front();
            worklist.pop_front();
            const Heap::Ref ref = heap.find(h);
            if (!ref || heap.leaf(ref)) {
                continue;
            }

            const EntryKind kind = heap.kind(ref);
            if (kind == EntryKind::Object) {
                const std::uint32_t layout_id = heap.type(ref);
                if (layout_id < image.layouts.size()) {
                    const auto field_types = collect_layout_fields(image, layout_id);
                    for (std::uint32_t i = 0; i < field_types.size(); ++i) {
                        if (!heap.initialized(ref, i)) {
                            continue;
                        }
                        const std::uint32_t tid = field_types[i];
                        if (tid < image.types.size() && nvr::is_reference(image.types[tid].kind)) {
                            enqueue(heap.field(ref, i));
                        }
                    }
                }
            } else if (kind == EntryKind::Array || kind == EntryKind::List) {
                const std::uint32_t type_id = heap.type(ref);
                if (type_id < image.types.size()) {
                    const nvr::Type& col_type = image.types[type_id];
                    const std::uint32_t elem_type_id = col_type.reference;
                    if (const auto* agg = nvr::aggregate_components(image, elem_type_id)) {
                        const std::size_t stride = agg->size();
                        const std::size_t len = heap.length(ref);
                        if (stride > 0) {
                            for (std::size_t base = 0; base + stride <= len; base += stride) {
                                for (std::size_t c = 0; c < stride; ++c) {
                                    const std::uint32_t cid = (*agg)[c];
                                    if (cid < image.types.size() && nvr::is_reference(image.types[cid].kind)) {
                                        enqueue(heap.element(ref, base + c));
                                    }
                                }
                            }
                        }
                    } else if (elem_type_id < image.types.size() &&
                               nvr::is_reference(image.types[elem_type_id].kind)) {
                        const std::size_t len = heap.length(ref);
                        for (std::size_t i = 0; i < len; ++i) {
                            enqueue(heap.element(ref, i));
                        }
                    }
                }
            }
        }

        if (promoted > 0 && metrics_) {
            metrics_->inc_region_publications(promoted);
        }
        return promoted;
    }

    // Publishes `child_handle` when stored into an already-Shared container.
    std::size_t publish_if_container_shared(const nvr::Image& image,
                                            const Heap& heap,
                                            std::uint64_t container_handle,
                                            std::uint64_t child_handle) {
        if (child_handle == 0 || !is_shared(container_handle)) {
            return 0;
        }
        return publish_graph(image, heap, child_handle);
    }

    // Reclaims still-private objects allocated by `owner`. Returns total heap cells freed.
    // Must be called under `heap_mutex_`.
    std::uint64_t reclaim_task_private(Heap& heap, TaskKey owner, TaskPrivateSet& private_set) {
        std::uint64_t freed_cells = 0;
        std::size_t freed_count = 0;

        for (const std::uint64_t handle : private_set.handles) {
            if (handle == 0) {
                continue;
            }
            OwnershipEntry* e = find_entry_mut(handle);
            if (!e) {
                continue;
            }
            if (e->state != RegionOwnership::TaskPrivate ||
                e->owner_slot != owner.slot ||
                e->owner_generation != owner.generation) {
                continue;
            }
            if (e->has_external_ref || e->nvr_region_pinned || e->soft_cell) {
                // Transfer ownership responsibility to shared GC sweep.
                e->state = RegionOwnership::Shared;
                e->owner_slot = 0;
                e->owner_generation = 0;
                continue;
            }

            const Heap::Ref ref = heap.find(handle);
            if (!ref) {
                *e = OwnershipEntry{};
                continue;
            }
            if (heap.in_region(ref) || heap.is_storage_handle(handle) || heap.retained_storage(handle) > 0) {
                e->state = RegionOwnership::Shared;
                e->owner_slot = 0;
                e->owner_generation = 0;
                continue;
            }

            freed_cells += heap.cells_released_by(handle, ref);
            heap.free(handle);
            *e = OwnershipEntry{};
            ++freed_count;
        }

        private_set.clear();
        if (freed_count > 0 && metrics_) {
            metrics_->inc_region_bulk_reclaimed(freed_count);
        }
        return freed_cells;
    }

    void clear_handle(std::uint64_t handle) noexcept {
        if (OwnershipEntry* e = find_entry_mut(handle)) {
            *e = OwnershipEntry{};
        }
    }

    static std::vector<std::uint32_t> collect_layout_fields(const nvr::Image& image,
                                                            std::uint32_t layout_id) {
        std::vector<std::uint32_t> chain;
        std::uint32_t cur = layout_id;
        std::size_t guard = 0;
        while (cur != nvr::absent && cur < image.layouts.size() && guard < image.layouts.size()) {
            chain.push_back(cur);
            cur = image.layouts[cur].parent;
            ++guard;
        }
        std::vector<std::uint32_t> fields;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            const auto& f = image.layouts[*it].fields;
            fields.insert(fields.end(), f.begin(), f.end());
        }
        return fields;
    }

private:
    OwnershipEntry& ensure_entry(std::uint64_t handle) {
        const std::size_t page_idx = static_cast<std::size_t>(handle >> kPageBits);
        if (page_idx >= pages_.size()) {
            pages_.resize(page_idx + 1);
        }
        if (!pages_[page_idx]) {
            pages_[page_idx] = std::make_unique<Page>();
        }
        return pages_[page_idx]->entries[static_cast<std::size_t>(handle & kPageMask)];
    }

    OwnershipEntry* find_entry_mut(std::uint64_t handle) noexcept {
        const std::size_t page_idx = static_cast<std::size_t>(handle >> kPageBits);
        if (page_idx >= pages_.size() || !pages_[page_idx]) {
            return nullptr;
        }
        return &pages_[page_idx]->entries[static_cast<std::size_t>(handle & kPageMask)];
    }

    SchedulerMetrics* metrics_ = nullptr;
    std::vector<std::unique_ptr<Page>> pages_;
};

} // namespace neura::nvm
