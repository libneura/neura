#pragma once

#include <cstddef>
#include <cstdint>

#if defined(__linux__)
#include <sys/mman.h>
#endif

namespace neura::util {

// Large pages for memory that a program writes all through. The first write
// to a page of 4 KiB is a fault, which for a growing heap costs about as much
// as filling the page; a page of 2 MiB takes one fault for 512 of them, and
// one entry of the processor's address cache.
//
// The rule for who may ask: memory whose owner already holds
// huge_page_threshold, so that a page it does not fill adds at most a
// quarter to what it uses. Small programs, idle servers and workers never
// reach that. Where the system grants no such pages, the memory has small
// ones and works the same.
inline constexpr std::size_t huge_page_bytes = std::size_t{2} << 20;
inline constexpr std::size_t huge_page_threshold = std::size_t{8} << 20;

// Asks for large pages for the whole ones within `bytes` from `start`.
inline void prefer_huge_pages([[maybe_unused]] void* start, [[maybe_unused]] std::size_t bytes) noexcept {
#if defined(__linux__)
    const auto from = (reinterpret_cast<std::uintptr_t>(start) + huge_page_bytes - 1) & ~(huge_page_bytes - 1);
    const auto end = (reinterpret_cast<std::uintptr_t>(start) + bytes) & ~(huge_page_bytes - 1);
    if (from < end) (void)::madvise(reinterpret_cast<void*>(from), end - from, MADV_HUGEPAGE);
#endif
}

#if defined(__linux__)
// One large page of zeros at a multiple of its size, or null without memory.
inline void* map_huge_page() noexcept {
    constexpr auto map = [](std::size_t bytes) {
        void* memory = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        return memory == MAP_FAILED ? nullptr : static_cast<unsigned char*>(memory);
    };
    auto* page = map(huge_page_bytes);
    if (page == nullptr) return nullptr;
    if (reinterpret_cast<std::uintptr_t>(page) % huge_page_bytes != 0) {
        (void)::munmap(page, huge_page_bytes);
        auto* wide = map(2 * huge_page_bytes);
        if (wide == nullptr) return nullptr;
        const auto before = (huge_page_bytes - reinterpret_cast<std::uintptr_t>(wide) % huge_page_bytes) % huge_page_bytes;
        page = wide + before;
        if (before != 0) (void)::munmap(wide, before);
        (void)::munmap(page + huge_page_bytes, huge_page_bytes - before);
    }
    prefer_huge_pages(page, huge_page_bytes);
    return page;
}

inline void unmap_huge_page(void* page) noexcept { (void)::munmap(page, huge_page_bytes); }
#endif

} // namespace neura::util
