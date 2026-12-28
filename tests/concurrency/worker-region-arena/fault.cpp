// This executable interposes allocation only to sweep the failure positions
// of new handle/page/header construction. No test hook is needed in Heap.
#include "nvm/heap.hpp"

#include <array>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <new>
#include <thread>

namespace {
std::ptrdiff_t fail_after = -1;
std::size_t live_allocations = 0;

void check(bool condition, const char* what) {
    if (!condition) {
        std::cerr << what << '\n';
        std::exit(1);
    }
}
}

void* operator new(std::size_t bytes) {
    if (fail_after >= 0 && fail_after-- == 0) throw std::bad_alloc{};
    if (auto* allocated = std::malloc(bytes ? bytes : 1)) {
        ++live_allocations;
        return allocated;
    }
    throw std::bad_alloc{};
}

[[gnu::noinline]] void operator delete(void* bytes) noexcept {
    if (bytes) {
        --live_allocations;
        std::free(bytes);
    }
}

void operator delete(void* bytes, std::size_t) noexcept { ::operator delete(bytes); }
void* operator new[](std::size_t bytes) { return ::operator new(bytes); }
void operator delete[](void* bytes) noexcept { ::operator delete(bytes); }
void operator delete[](void* bytes, std::size_t) noexcept { ::operator delete(bytes); }

int main() {
    using neura::nvm::Heap;
    const std::array<std::uint64_t, 2> words{13, 0xbeefdead12345678ULL};
    unsigned failures = 0;
    // A heap leaves pages, chunks and its handle table to caches of its thread.
    // A thread of its own for each position starts with empty caches, so that
    // every reservation allocates, and frees them before the count is compared.
    for (std::ptrdiff_t position = 0; position < 16; ++position) {
        const auto baseline = live_allocations;
        std::thread([&] {
            Heap heap;
            auto parcel = Heap::FinalizedWideArray::build(31, words);
            check(parcel.has_value(), "could not construct test parcel");
            const auto* original = parcel->words().data();
            std::uint64_t handle = 0;
            fail_after = position;
            try {
                handle = heap.adopt_wide_array(std::move(*parcel));
            } catch (const std::bad_alloc&) {
                fail_after = -1;
                ++failures;
                check(heap.last_handle() == 0 && !heap.find(1), "failed adoption published a handle");
                check(parcel->words().data() == original, "failed adoption consumed a worker buffer");
                check(heap.check().empty(), "failed adoption left inconsistent metadata");
                handle = heap.adopt_wide_array(std::move(*parcel));
            }
            fail_after = -1;
            const auto entry = heap.find(handle);
            check(handle == 1 && entry && heap.elements(entry).data == original &&
                  heap.element(entry, 1) == words[1] && parcel->words().empty(),
                  "retry did not transfer the same original allocation");
            heap.free(handle);
        }).join();
        check(live_allocations == baseline, "adoption or rollback leaked native allocation");
        if (failures == static_cast<unsigned>(position)) break;
    }
#if defined(NEURA_HEAP_ADDRESS_SANITIZER) && !defined(NEURA_HEAP_POOL_UNDER_SANITIZERS)
    // The heap's condition for no pool (Blocks::pooled). Three allocations are
    // left: the table of pages, the list of live pages and the page's handles.
    // The pool's lists of groups and of chunks are never made, and the
    // header's block comes from malloc.
    check(failures == 3, "did not exercise the three handle and page allocation failures");
#else
    check(failures >= 4, "did not exercise canonical page/header allocation failures");
#endif
    std::cout << "allocation_failures_rolled_back=" << failures << '\n';
}
