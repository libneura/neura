// A preload for tests/server/server_host_test.py (test_host_memory_failure): it
// replaces operator new, and the main thread's first allocation of exactly
// NEURA_HOST_FAULT_SIZE bytes fails the way NEURA_HOST_FAULT says:
//   bad_alloc            what a failed operator new does (the host's new handler runs first);
//   length_error         std::length_error, a size past a container's max_size;
//   bad_array_new_length std::bad_array_new_length, from size arithmetic.
// The test passes `--config` a value of that size, which read_options copies in
// main's try block. main must end each fault with its documented status (71,
// 70, 70; docs/runtime/NVM.md, "Host memory"). Other threads, and the
// allocations of other sizes, are untouched.
#include <cstdlib>
#include <cstring>
#include <new>
#include <stdexcept>

#include <sys/syscall.h>
#include <unistd.h>

namespace {

bool fails(std::size_t size) {
    static const char* const text = std::getenv("NEURA_HOST_FAULT_SIZE");
    return text && std::strtoull(text, nullptr, 10) == size;
}

bool main_thread() { return syscall(SYS_gettid) == getpid(); }

void* take(std::size_t size) {
    for (;;) {
        if (void* memory = std::malloc(size ? size : 1)) return memory;
        const auto handler = std::get_new_handler();
        if (!handler) throw std::bad_alloc();
        handler();
    }
}

} // namespace

void* operator new(std::size_t size) {
    if (main_thread() && fails(size)) {
        const char* fault = std::getenv("NEURA_HOST_FAULT");
        if (fault && std::strcmp(fault, "length_error") == 0) throw std::length_error("host_fault_preload");
        if (fault && std::strcmp(fault, "bad_array_new_length") == 0) throw std::bad_array_new_length();
        // A real failure: the allocation fails, so the new handler (the host's, if it installed one) runs.
        const auto handler = std::get_new_handler();
        if (!handler) throw std::bad_alloc();
        handler();
    }
    return take(size);
}

void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
