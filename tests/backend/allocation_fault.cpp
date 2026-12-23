#include "allocation_fault.hpp"

#include <cstdlib>
#include <new>

#if defined(_WIN32)
#include <malloc.h>
#endif

namespace {

struct FaultState {
    bool armed = false;
    bool fired = false;
    std::size_t countdown = 0;
    std::size_t count = 0;
};

thread_local FaultState state;

} // namespace

namespace neura::testing {

AllocationFault::AllocationFault(std::size_t nth) {
    state = {true, false, nth, 0};
}

AllocationFault::~AllocationFault() { state.armed = false; }
bool AllocationFault::fired() const { return state.fired; }
std::size_t AllocationFault::allocations() const { return state.count; }
void AllocationFault::disarm() { state.armed = false; }

} // namespace neura::testing

// Replaces the plain, array, nothrow, and sized forms, each through the plain
// pair below. The C++ library's own array and nothrow forms forward to the
// plain ones, but a sanitizer runtime supplies every form itself, and memory
// from its nothrow `new` (which std::stable_sort uses) must not reach the
// `free` in this file's `delete`. The aligned forms (the heap's chunks) are
// counted and fail the same way, with a pair of their own.
//
// A failure, injected or real, goes through the new handler as the standard
// form does: with one installed (platform::end_process_when_host_memory_runs_out)
// the handler runs, and only without one does the call throw.
namespace {

template<class Allocate>
void* allocate_or_fail(const Allocate& allocate) {
    bool fail = false;
    if (state.armed) {
        ++state.count;
        if (state.countdown != 0 && --state.countdown == 0) {
            state.armed = false;
            state.fired = true;
            fail = true;
        }
    }
    for (;;) {
        if (!fail) {
            if (void* memory = allocate()) return memory;
        }
        fail = false;
        const std::new_handler handler = std::get_new_handler();
        if (handler == nullptr) throw std::bad_alloc();
        handler();
    }
}

void* aligned_memory(std::size_t size, std::size_t alignment) {
#if defined(_WIN32)
    return _aligned_malloc(size == 0 ? 1 : size, alignment);
#else
    return std::aligned_alloc(alignment, (size + alignment - 1) / alignment * alignment + (size == 0 ? alignment : 0));
#endif
}

void free_aligned_memory(void* memory) noexcept {
#if defined(_WIN32)
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}

} // namespace

void* operator new(std::size_t size) {
    return allocate_or_fail([&] { return std::malloc(size == 0 ? 1 : size); });
}

void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return operator new(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void* operator new[](std::size_t size) { return operator new(size); }
void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept { return operator new(size, tag); }

void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { std::free(memory); }

void* operator new(std::size_t size, std::align_val_t alignment) {
    return allocate_or_fail([&] { return aligned_memory(size, static_cast<std::size_t>(alignment)); });
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try {
        return operator new(size, alignment);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, std::align_val_t alignment) { return operator new(size, alignment); }
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t& tag) noexcept {
    return operator new(size, alignment, tag);
}

void operator delete(void* memory, std::align_val_t) noexcept { free_aligned_memory(memory); }
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept { free_aligned_memory(memory); }
void operator delete(void* memory, std::align_val_t, const std::nothrow_t&) noexcept { free_aligned_memory(memory); }
void operator delete[](void* memory, std::align_val_t) noexcept { free_aligned_memory(memory); }
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept { free_aligned_memory(memory); }
void operator delete[](void* memory, std::align_val_t, const std::nothrow_t&) noexcept { free_aligned_memory(memory); }
