#include "server/worker_arena.hpp"

#include <cstdlib>

#if defined(__linux__) && defined(__GLIBC__)
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define NEURA_NO_WORKER_ARENA 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define NEURA_NO_WORKER_ARENA 1
#endif
#endif
#else
#define NEURA_NO_WORKER_ARENA 1
#endif

#ifdef NEURA_NO_WORKER_ARENA

namespace neura::server {
bool activate_worker_arena(std::size_t) { return false; }
std::size_t worker_arena_used() { return 0; }
bool in_worker_arena(const void*) { return false; }
} // namespace neura::server

#else

#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <malloc.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
void* __libc_malloc(std::size_t);
void __libc_free(void*);
void* __libc_calloc(std::size_t, std::size_t);
void* __libc_realloc(void*, std::size_t);
void* __libc_memalign(std::size_t, std::size_t);
void* __libc_valloc(std::size_t);
void* __libc_pvalloc(std::size_t);
}

namespace neura::server {
namespace {

// Every block starts with its size, in a header that keeps it aligned. The
// size is a class's, a multiple of 16; its lowest bit marks a freed block.
constexpr std::size_t header = 16;
constexpr std::size_t freed_mark = 1;

// The size classes: every 16 bytes up to 1 KiB, then four to a doubling.
constexpr std::size_t fine_limit = 1024;
constexpr std::size_t fine_classes = fine_limit / header;
struct SizeClass {
    std::size_t index;
    std::size_t bytes;
};
constexpr SizeClass class_of(std::size_t size) {
    if (size <= fine_limit) {
        const auto units = size == 0 ? 1 : (size + header - 1) / header;
        return {units - 1, units * header};
    }
    const auto last = size - 1;
    const auto width = static_cast<std::size_t>(std::bit_width(last));
    const auto step = width - 3;
    return {fine_classes + (width - 11) * 4 + ((last >> step) & 3), ((last >> step) + 1) << step};
}
constexpr std::size_t class_count = class_of(worker_arena_large - 1).index + 1;
static_assert(class_of(fine_limit + 1).index == fine_classes && class_of(2048).bytes == 2048 &&
              class_of(2049).index == class_of(2048).index + 1);

// The blocks a thread freed, by class, each holding the next one's address. A
// block goes to the list of the thread that frees it; a thread that ends
// leaves its lists unused.
constinit thread_local std::array<void*, class_count> freed_blocks{};

// Set once, by the only thread the process then has; constant initialization
// makes them null for the allocations made before any constructor runs.
std::uintptr_t region_begin = 0;
std::uintptr_t region_end = 0;
// The program break at activation: blocks below it were allocated before.
std::uintptr_t inherited_break = 0;
std::atomic<std::uintptr_t> next_free{0};

bool active() { return region_begin != 0; }

bool in_region(const void* memory) {
    const auto at = reinterpret_cast<std::uintptr_t>(memory);
    return at >= region_begin && at < region_end;
}

// Whether a block outside the region was allocated before activation in the
// heap the program break ends, which starts above the program's own data.
// Blocks glibc maps lie above that heap, or, in the kernel's legacy layout
// (an unlimited stack), below the program; neither is one of these.
bool inherited(const void* memory) {
    const auto at = reinterpret_cast<std::uintptr_t>(memory);
    return at > reinterpret_cast<std::uintptr_t>(&next_free) && at < inherited_break;
}

std::size_t& size_of(void* block) { return *(static_cast<std::size_t*>(block) - 2); }

// A block of the region: one this thread freed of the same class, else the
// next unused bytes, which are zero; null when they do not fit. `alignment` is
// a power of two. `zeroed` asks for zeros in a block used before too.
void* take(std::size_t size, std::size_t alignment, bool zeroed = false) {
    if (size >= worker_arena_large || alignment >= worker_arena_large) return nullptr;
    const auto wanted = class_of(size);
    if (alignment <= header) {
        if (void* memory = freed_blocks[wanted.index]) {
            std::memcpy(&freed_blocks[wanted.index], memory, sizeof(void*));
            size_of(memory) = wanted.bytes;
            if (zeroed) std::memset(memory, 0, size);
            return memory;
        }
    }
    auto start = next_free.load(std::memory_order_relaxed);
    for (;;) {
        const auto block = (start + header + alignment - 1) & ~(std::uintptr_t{alignment} - 1);
        const auto end = block + wanted.bytes;
        if (end > region_end) return nullptr;
        if (next_free.compare_exchange_weak(start, end, std::memory_order_relaxed)) {
            auto* memory = reinterpret_cast<void*>(block);
            size_of(memory) = wanted.bytes;
            return memory;
        }
    }
}

// Takes back a block of the region. Freeing one twice ends the process, as
// glibc does where it notices.
void give_back(void* memory) {
    auto& size = size_of(memory);
    if ((size & freed_mark) != 0) std::abort();
    auto& first = freed_blocks[class_of(size).index];
    std::memcpy(memory, &first, sizeof(void*));
    first = memory;
    size |= freed_mark;
}

std::size_t libc_usable_size(void* memory) {
    using Usable = std::size_t (*)(void*);
    static std::atomic<Usable> cached{nullptr};
    auto usable = cached.load(std::memory_order_relaxed);
    if (usable == nullptr) {
        usable = reinterpret_cast<Usable>(::dlsym(RTLD_NEXT, "malloc_usable_size"));
        cached.store(usable, std::memory_order_relaxed);
    }
    return usable == nullptr ? 0 : usable(memory);
}

void* allocate(std::size_t size) {
    if (active()) {
        if (void* memory = take(size, header)) return memory;
    }
    return __libc_malloc(size);
}

void* allocate_aligned(std::size_t alignment, std::size_t size) {
    if (active() && alignment != 0 && (alignment & (alignment - 1)) == 0) {
        if (void* memory = take(size, alignment < header ? header : alignment)) return memory;
    }
    return __libc_memalign(alignment, size);
}

void release(void* memory) {
    if (memory == nullptr) return;
    if (active()) {
        if (in_region(memory)) return give_back(memory);
        if (inherited(memory)) return;
    }
    __libc_free(memory);
}

void* resize(void* memory, std::size_t size) {
    if (memory == nullptr) return allocate(size);
    if (!active() || (!in_region(memory) && !inherited(memory))) return __libc_realloc(memory, size);
    if (size == 0) { // As glibc: frees, and returns nothing.
        release(memory);
        return nullptr;
    }
    std::size_t old = 0;
    if (in_region(memory)) {
        old = size_of(memory);
        if (size <= old) return memory;
        // The last block grows where it is.
        const auto block = reinterpret_cast<std::uintptr_t>(memory);
        auto expected = block + old;
        const auto grown = size < worker_arena_large ? class_of(size).bytes : 0;
        if (grown != 0 && block + grown <= region_end &&
            next_free.compare_exchange_strong(expected, block + grown, std::memory_order_relaxed)) {
            size_of(memory) = grown;
            return memory;
        }
    } else {
        old = libc_usable_size(memory);
    }
    void* copy = allocate(size);
    if (copy == nullptr) return nullptr;
    std::memcpy(copy, memory, old < size ? old : size);
    release(memory);
    return copy;
}

} // namespace

bool activate_worker_arena(std::size_t capacity) {
    if (active()) return true;
    void* region = ::mmap(nullptr, capacity, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (region == MAP_FAILED) return false;
    inherited_break = reinterpret_cast<std::uintptr_t>(::sbrk(0));
    next_free.store(reinterpret_cast<std::uintptr_t>(region), std::memory_order_relaxed);
    region_end = reinterpret_cast<std::uintptr_t>(region) + capacity;
    region_begin = reinterpret_cast<std::uintptr_t>(region);
    return true;
}

std::size_t worker_arena_used() {
    return active() ? static_cast<std::size_t>(next_free.load(std::memory_order_relaxed) - region_begin) : 0;
}

bool in_worker_arena(const void* memory) { return in_region(memory); }

} // namespace neura::server

// The process's malloc family. Every function of glibc that hands out or
// takes back a block is here: one left to glibc would be given a block of
// the region.
#define NEURA_EXPORT extern "C" __attribute__((visibility("default")))

NEURA_EXPORT void* malloc(std::size_t size) noexcept { return neura::server::allocate(size); }

NEURA_EXPORT void free(void* memory) noexcept { neura::server::release(memory); }

NEURA_EXPORT void* calloc(std::size_t count, std::size_t size) noexcept {
    if (neura::server::active()) {
        std::size_t bytes = 0;
        if (!__builtin_mul_overflow(count, size, &bytes)) {
            if (void* memory = neura::server::take(bytes, neura::server::header, true)) return memory;
        }
    }
    return __libc_calloc(count, size);
}

NEURA_EXPORT void* realloc(void* memory, std::size_t size) noexcept { return neura::server::resize(memory, size); }

NEURA_EXPORT void* reallocarray(void* memory, std::size_t count, std::size_t size) noexcept {
    std::size_t bytes = 0;
    if (__builtin_mul_overflow(count, size, &bytes)) {
        errno = ENOMEM;
        return nullptr;
    }
    return neura::server::resize(memory, bytes);
}

NEURA_EXPORT void* memalign(std::size_t alignment, std::size_t size) noexcept {
    return neura::server::allocate_aligned(alignment, size);
}

NEURA_EXPORT void* aligned_alloc(std::size_t alignment, std::size_t size) noexcept {
    return neura::server::allocate_aligned(alignment, size);
}

NEURA_EXPORT int posix_memalign(void** result, std::size_t alignment, std::size_t size) noexcept {
    if (alignment % sizeof(void*) != 0 || alignment == 0 || (alignment & (alignment - 1)) != 0) return EINVAL;
    void* memory = neura::server::allocate_aligned(alignment, size);
    if (memory == nullptr) return ENOMEM;
    *result = memory;
    return 0;
}

NEURA_EXPORT void* valloc(std::size_t size) noexcept { return __libc_valloc(size); }

NEURA_EXPORT void* pvalloc(std::size_t size) noexcept { return __libc_pvalloc(size); }

NEURA_EXPORT std::size_t malloc_usable_size(void* memory) noexcept {
    if (memory == nullptr) return 0;
    return neura::server::in_worker_arena(memory) ? neura::server::size_of(memory)
                                                  : neura::server::libc_usable_size(memory);
}

#endif
