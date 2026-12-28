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
//
// test_cut_assignment: with NEURA_HOST_CUT_ASSIGN set, it also cuts the first
// write of a bodyless request's Assign and BodyEnd, as a short send(2) before
// a worker's death would: "before" one byte short of the whole Assign frame,
// "after" at its end. The rest of the write then fails with EPIPE, once the
// file NEURA_HOST_CUT_WAIT names, if set, is no longer empty.
//
// stopped_worker_is_killed: with NEURA_HOST_STOP_AT_EXIT naming a file that
// does not exist yet, the first zygote-forked worker to reach _exit, its
// answer sent, makes the file and stops itself (SIGSTOP) instead of exiting.
// The preload reaches workers only under --allow-env.
//
// test_stopped_startup_worker: with NEURA_HOST_SLOW_EXIT set, a process that
// leaves through exit() stays that many milliseconds more, its static objects
// destroyed and its other threads still running.
//
// test_failed_start_while_spawner_goes_to_sleep: with NEURA_HOST_SLOW_WAIT set,
// a thread that has found its condition false goes to sleep on it that many
// milliseconds later. It holds the mutex until then, so only a notifier that
// changes the condition without the mutex can come in between. The main
// thread's wait for a child to exit takes a quarter of that time longer.
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <new>
#include <stdexcept>

#include <csignal>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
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

extern "C" ssize_t send(int descriptor, const void* data, std::size_t size, int flags) {
    static const char* const cut = std::getenv("NEURA_HOST_CUT_ASSIGN");
    static std::atomic<int> cut_descriptor{-1};
    static std::atomic<bool> done{false};
    const auto pass = [&](std::size_t bytes) {
        return static_cast<ssize_t>(syscall(SYS_sendto, descriptor, data, bytes, flags, nullptr, 0));
    };
    if (cut == nullptr) return pass(size);
    if (cut_descriptor.load() == descriptor) {
        cut_descriptor.store(-1);
        if (const char* path = std::getenv("NEURA_HOST_CUT_WAIT")) {
            struct stat file{};
            for (int i = 0; i < 1000 && (::stat(path, &file) != 0 || file.st_size == 0); ++i) ::usleep(10'000);
        }
        errno = EPIPE;
        return -1;
    }
    // A frame is its length, 4 bytes, its kind (2, Assign; 4, BodyEnd) and its
    // payload (src/server/worker_wire.hpp): the two frames in one write.
    constexpr unsigned char body_end[5] = {1, 0, 0, 0, 4};
    const auto* bytes = static_cast<const unsigned char*>(data);
    if (size > 2 * sizeof body_end && bytes[4] == 2 &&
        std::memcmp(bytes + size - sizeof body_end, body_end, sizeof body_end) == 0 && !done.exchange(true)) {
        cut_descriptor.store(descriptor);
        return pass(size - sizeof body_end - (std::strcmp(cut, "before") == 0 ? 1 : 0));
    }
    return pass(size);
}

extern "C" void _exit(int status) {
    if (const char* marker = std::getenv("NEURA_HOST_STOP_AT_EXIT")) {
        char name[17]{};
        if (::prctl(PR_GET_NAME, name, 0, 0, 0) == 0 && std::strcmp(name, "neura-worker") == 0) {
            const int made = ::open(marker, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
            if (made >= 0) {
                ::close(made);
                std::raise(SIGSTOP);
            }
        }
    }
    syscall(SYS_exit_group, status);
    __builtin_unreachable();
}

namespace {
unsigned long slow_wait() {
    static const char* const text = std::getenv("NEURA_HOST_SLOW_WAIT");
    return text ? std::strtoul(text, nullptr, 10) * 1000 : 0;
}
} // namespace

extern "C" pid_t waitpid(pid_t child, int* status, int options) {
    if (slow_wait() != 0 && main_thread()) ::usleep(static_cast<useconds_t>(slow_wait() / 4));
    return static_cast<pid_t>(syscall(SYS_wait4, child, status, options, nullptr));
}

extern "C" int pthread_cond_wait(pthread_cond_t* condition, pthread_mutex_t* mutex) {
    static const auto wait = reinterpret_cast<int (*)(pthread_cond_t*, pthread_mutex_t*)>(::dlsym(RTLD_NEXT, "pthread_cond_wait"));
    if (slow_wait() != 0) ::usleep(static_cast<useconds_t>(slow_wait()));
    return wait(condition, mutex);
}

__attribute__((destructor)) static void slow_exit() {
    if (const char* text = std::getenv("NEURA_HOST_SLOW_EXIT")) ::usleep(static_cast<useconds_t>(std::strtoul(text, nullptr, 10) * 1000));
}
