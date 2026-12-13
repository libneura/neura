#pragma once

#include "heap.hpp"

namespace neura::nvm {

// Initialized, non-nil strong handle plus the cell's physical layout/type and
// kind. An identifier, never a retained Heap::Ref. Callers still prove the
// source is initialized, strong, and typed; this checks physical identity.
struct ManagedRoot {
    std::uint64_t handle;
    std::uint32_t heap_type;
    EntryKind kind;

    bool matches_live(const Heap& heap) const {
        const auto ref = heap.find(handle);
        return ref && heap.type(ref) == heap_type && heap.kind(ref) == kind;
    }
};

} // namespace neura::nvm
