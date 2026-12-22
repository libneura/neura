// The one-shot workers' allocator (src/server/worker_arena.hpp). This program
// links it, so its malloc family is the one under test, before and after
// activation, which cannot be undone.
#include "server/worker_arena.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <set>
#include <string>
#include <sys/personality.h>
#include <unistd.h>
#include <thread>
#include <vector>

using neura::server::in_worker_arena;
using neura::server::worker_arena_used;

namespace {

int failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

// Keeps the compiler from removing an allocation it can see through.
void* kept(void* memory) {
    asm volatile("" : "+r"(memory)::"memory");
    return memory;
}

bool filled(const void* memory, unsigned char byte, std::size_t size) {
    const auto* at = static_cast<const unsigned char*>(memory);
    for (std::size_t i = 0; i < size; ++i) {
        if (at[i] != byte) return false;
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    // Once more in the legacy layout, where glibc's mapped blocks lie below
    // the heap (as with an unlimited stack).
    const bool legacy = argc > 1;
    constexpr std::size_t capacity = 4 << 20;
    char* before = static_cast<char*>(kept(std::malloc(100)));
    char* before_grown = static_cast<char*>(kept(std::malloc(100)));
    std::memset(before, 'a', 100);
    std::memset(before_grown, 'b', 100);
    check(!in_worker_arena(before) && worker_arena_used() == 0, "no region before activation");
    if (!neura::server::activate_worker_arena(capacity)) {
        std::puts("worker arena tests skipped: this build has no arena");
        return 0;
    }

    void* block = kept(std::malloc(40));
    check(in_worker_arena(block), "malloc takes from the region");
    check(reinterpret_cast<std::uintptr_t>(block) % 16 == 0 && malloc_usable_size(block) >= 40, "alignment and size");
    void* other = kept(std::malloc(0));
    check(other != nullptr && other != block, "an empty block is its own");
    std::free(block);
    check(kept(std::malloc(40)) != block, "a freed block is not handed out again");

    // Allocations made through libstdc++ and libc use the same family, so
    // that either side may free what the other took.
    auto* number = new std::uint64_t(7);
    check(in_worker_arena(number), "operator new");
    delete number;
    char* copy = static_cast<char*>(kept(::strdup("copied by the C library")));
    check(in_worker_arena(copy), "strdup inside libc");
    std::free(copy);

    auto* zeroed = static_cast<unsigned char*>(kept(std::calloc(100, 30)));
    check(in_worker_arena(zeroed) && filled(zeroed, 0, 3000), "calloc is zeroed");
    errno = 0;
    check(kept(std::calloc(SIZE_MAX / 2, 4)) == nullptr && errno == ENOMEM, "calloc overflow");
    check(kept(::reallocarray(nullptr, SIZE_MAX / 2, 4)) == nullptr, "reallocarray overflow");

    // The last block grows where it is; an earlier one moves with its bytes.
    char* growing = static_cast<char*>(kept(std::malloc(64)));
    std::memset(growing, 'g', 64);
    check(kept(std::realloc(growing, 256)) == growing, "the last block grows in place");
    kept(std::malloc(8));
    char* moved = static_cast<char*>(kept(std::realloc(growing, 1024)));
    check(moved != growing && filled(moved, 'g', 64), "realloc keeps the bytes");
    check(kept(std::realloc(moved, 16)) == moved, "shrinking keeps the block");
    char* large = static_cast<char*>(kept(std::realloc(moved, 1 << 20)));
    check(!in_worker_arena(large) && filled(large, 'g', 64), "growing past the large size leaves the region");
    std::free(large);
    char* reallocated = static_cast<char*>(kept(::reallocarray(std::malloc(32), 16, 8)));
    check(in_worker_arena(reallocated) && malloc_usable_size(reallocated) >= 128, "reallocarray in the region");

    // Blocks from before activation: freeing one writes nothing, and
    // reallocating one copies it.
    std::free(before);
    check(filled(before, 'a', 100), "a block from before is left alone");
    char* grown = static_cast<char*>(kept(std::realloc(before_grown, 500)));
    check(in_worker_arena(grown) && filled(grown, 'b', 100), "realloc of a block from before");

    for (const std::size_t alignment : {std::size_t{8}, std::size_t{64}, std::size_t{4096}}) {
        void* aligned = kept(std::aligned_alloc(alignment, alignment * 2));
        check(in_worker_arena(aligned) && reinterpret_cast<std::uintptr_t>(aligned) % alignment == 0, "aligned_alloc");
        std::free(aligned);
        void* posix = nullptr;
        check(::posix_memalign(&posix, alignment, 100) == 0 &&
                  reinterpret_cast<std::uintptr_t>(posix) % alignment == 0, "posix_memalign");
        std::free(posix);
    }
    void* unused = nullptr;
    check(::posix_memalign(&unused, 24, 8) == EINVAL, "posix_memalign refuses a bad alignment");

    const auto mapped = ::mallinfo2().hblks;
    // Above the largest threshold glibc raises to, so it is mapped.
    void* big = kept(std::malloc(std::size_t{40} << 20));
    check(big != nullptr && !in_worker_arena(big), "a large block comes from glibc");
    check(::mallinfo2().hblks == mapped + 1, "glibc maps the large block");
    std::free(big);
    check(::mallinfo2().hblks == mapped, "and takes it back");

    std::vector<std::thread> threads;
    std::vector<std::vector<void*>> blocks(4);
    for (auto& own : blocks) {
        threads.emplace_back([&own] {
            for (int i = 0; i < 2000; ++i) {
                void* memory = std::malloc(48);
                std::memset(memory, i & 0xff, 48);
                own.push_back(memory);
            }
        });
    }
    for (auto& thread : threads) thread.join();
    std::set<void*> distinct;
    bool intact = true;
    for (const auto& own : blocks) {
        for (std::size_t i = 0; i < own.size(); ++i) {
            distinct.insert(own[i]);
            intact = intact && filled(own[i], i & 0xff, 48);
            std::free(own[i]);
        }
    }
    check(distinct.size() == 8000 && intact, "threads get blocks of their own");

    // Past the region, glibc serves, and frees what it served.
    std::size_t outside = 0;
    for (int i = 0; i < 2000; ++i) {
        void* memory = kept(std::malloc(64 << 10));
        check(memory != nullptr, "churn past the region");
        if (!in_worker_arena(memory)) ++outside;
        std::memset(memory, 1, 64 << 10);
        std::free(memory);
    }
    check(outside > 1800, "the region is bounded");
    check(worker_arena_used() <= capacity, "used within capacity");
    std::string text(100, 'x'); // Small blocks still fit or fall back.
    check(text.size() == 100, "allocation after the churn");

    if (failures != 0) return 1;
    std::printf("worker arena tests passed%s\n", legacy ? " (legacy layout)" : "");
    std::fflush(stdout);
    if (!legacy && ::personality(ADDR_COMPAT_LAYOUT | static_cast<unsigned long>(::personality(0xffffffff))) != -1) {
        char again[] = "--legacy";
        char* arguments[] = {argv[0], again, nullptr};
        ::execv("/proc/self/exe", arguments);
        std::perror("execv");
        return 1;
    }
    return 0;
}
