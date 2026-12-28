#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <sys/mman.h>
#endif

namespace neura::platform {

// Memory for one large block that its owner writes from end to end at once: an
// image file read into memory, the graphs decoded from it. On Linux a block of
// at least one huge page is a mapping of its own that asks for huge pages, so
// that where the system grants them on request the first write to 2 MiB takes
// one page fault in place of 512; its mapping is whole huge pages. Other blocks
// come from operator new.
class Pages final : public std::pmr::memory_resource {
public:
    static constexpr std::size_t huge = std::size_t{2} << 20;

private:
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    static constexpr std::size_t whole(std::size_t bytes) { return (bytes + huge - 1) & ~(huge - 1); }

    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        if (bytes < huge) return std::pmr::new_delete_resource()->allocate(bytes, alignment);
        if (bytes > std::numeric_limits<std::size_t>::max() - 2 * huge || alignment > huge) throw std::bad_alloc();
        // A mapping with room for an aligned block, cut to it.
        const auto length = whole(bytes);
        void* mapped = ::mmap(nullptr, length + huge, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapped == MAP_FAILED) throw std::bad_alloc();
        const auto start = reinterpret_cast<std::uintptr_t>(mapped);
        const auto block = (start + huge - 1) & ~std::uintptr_t{huge - 1};
        if (block != start) (void)::munmap(mapped, block - start);
        (void)::munmap(reinterpret_cast<void*>(block + length), start + huge - block);
        // A system without huge pages refuses, and the block has small ones.
        (void)::madvise(reinterpret_cast<void*>(block), length, MADV_HUGEPAGE);
        return reinterpret_cast<void*>(block);
    }
    void do_deallocate(void* block, std::size_t bytes, std::size_t alignment) override {
        if (bytes < huge) return std::pmr::new_delete_resource()->deallocate(block, bytes, alignment);
        (void)::munmap(block, whole(bytes));
    }
#else
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }
    void do_deallocate(void* block, std::size_t bytes, std::size_t alignment) override {
        std::pmr::new_delete_resource()->deallocate(block, bytes, alignment);
    }
#endif
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return dynamic_cast<const Pages*>(&other) != nullptr;
    }
};

// Never destroyed: what it holds may have static storage and go later.
inline std::pmr::memory_resource* pages() {
    static auto* const resource = new Pages;
    return resource;
}

// Bytes in such a block. resize() leaves the bytes it adds as they are, for a
// reader that writes them next.
template <typename T>
struct PagesAllocator {
    using value_type = T;
    PagesAllocator() = default;
    template <typename U>
    PagesAllocator(const PagesAllocator<U>&) noexcept {}
    T* allocate(std::size_t n) {
        if (n > std::numeric_limits<std::size_t>::max() / sizeof(T)) throw std::bad_array_new_length();
        return static_cast<T*>(pages()->allocate(n * sizeof(T), alignof(T)));
    }
    void deallocate(T* block, std::size_t n) noexcept { pages()->deallocate(block, n * sizeof(T), alignof(T)); }
    template <typename U>
    void construct(U* at) noexcept { ::new (static_cast<void*>(at)) U; }
    template <typename U, typename... Args>
    void construct(U* at, Args&&... args) { std::construct_at(at, std::forward<Args>(args)...); }
    template <typename U>
    bool operator==(const PagesAllocator<U>&) const noexcept { return true; }
};

using PageBytes = std::vector<std::uint8_t, PagesAllocator<std::uint8_t>>;

} // namespace neura::platform
