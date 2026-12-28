#pragma once

// How far down the machine stack a chain of nested native activations may
// go (docs/runtime/NVM.md, "Recursive calls").
//
// The bound comes from the stack that is really there: the thread's own, or
// the one a thread runs a request on (server/request_stack.hpp), which says
// so while it does (Running). A chain gets at most half of what is left
// below it, so that what runs on top of the deepest activation (the
// runtime's helpers, the collector, a host service and the callbacks it
// makes, each of which can start a chain of its own) has the other half.

#include <algorithm>
#include <cstddef>
#include <cstdint>

#if !defined(_WIN32) && defined(__linux__)
#include <pthread.h>
#include <sys/auxv.h>
#include <sys/resource.h>
#include <unistd.h>
#define NEURA_STACK_BOUNDS 1
#endif

namespace neura::util::stack_bounds {

struct Bounds {
    // The lowest address of the stack and the first one above it; 0 when
    // unknown.
    std::uintptr_t low = 0;
    std::uintptr_t high = 0;
    bool holds(std::uintptr_t address) const { return low < address && address < high; }
};

// The most one chain takes of a thread's stack, and of a request's: a server
// keeps the stacks of its requests, with every page they touched.
inline constexpr std::size_t thread_chain_bytes = std::size_t{4} << 20;
inline constexpr std::size_t request_chain_bytes = std::size_t{1} << 20;
// The chain of a stack whose bounds nobody can name.
inline constexpr std::size_t unknown_chain_bytes = std::size_t{256} << 10;

// The lowest address a chain that starts at `here` may reach.
inline std::uintptr_t floor_of(std::uintptr_t here, const Bounds& request, const Bounds& thread) {
    if (request.holds(here)) return here - std::min<std::uintptr_t>((here - request.low) / 2, request_chain_bytes);
    if (thread.holds(here)) return here - std::min<std::uintptr_t>((here - thread.low) / 2, thread_chain_bytes);
    return here > unknown_chain_bytes ? here - unknown_chain_bytes : here;
}

namespace detail {
inline thread_local Bounds request;
inline thread_local Bounds thread;
inline thread_local bool asked = false;
// The most a chain of this thread takes (Narrow).
inline thread_local std::uintptr_t most = UINTPTR_MAX;

inline Bounds find([[maybe_unused]] std::uintptr_t here) {
#ifdef NEURA_STACK_BOUNDS
    if (::getpid() == ::gettid()) {
        // The initial thread's stack grows down to its limit from the top,
        // where the kernel puts the program's name. (The C library would read
        // /proc/self/maps for it.)
        const std::uintptr_t top = ::getauxval(AT_EXECFN);
        rlimit limit{};
        if (top > here && ::getrlimit(RLIMIT_STACK, &limit) == 0) {
            const auto bytes = std::min<rlim_t>(limit.rlim_cur, rlim_t{8} << 20);
            if (bytes > top - here) return {top - static_cast<std::uintptr_t>(bytes), top};
        }
        return {};
    }
    pthread_attr_t attributes;
    if (::pthread_getattr_np(::pthread_self(), &attributes) != 0) return {};
    void* address = nullptr;
    std::size_t bytes = 0;
    const bool found = ::pthread_attr_getstack(&attributes, &address, &bytes) == 0;
    ::pthread_attr_destroy(&attributes);
    if (!found) return {};
    const auto low = reinterpret_cast<std::uintptr_t>(address);
    return {low, low + bytes};
#else
    return {};
#endif
}
} // namespace detail

// An address in the machine stack's current frame, or just below it: a
// local's address may be on a sanitizer's fake stack instead.
inline std::uintptr_t here() {
#if defined(__GNUC__) || defined(__clang__)
    return reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
#else
    volatile char local = 0;
    return reinterpret_cast<std::uintptr_t>(&local);
#endif
}

// The floor of a chain that starts in the caller. Not inline: code on a
// request's stack can go on on another thread, and must not keep the address
// of a thread's variable over that.
#if defined(__GNUC__) || defined(__clang__)
[[gnu::noinline]]
#endif
inline std::uintptr_t chain_floor() {
    const auto from = here();
    if (!detail::request.holds(from) && !detail::asked) {
        detail::asked = true;
        detail::thread = detail::find(from);
    }
    const auto floor = floor_of(from, detail::request, detail::thread);
    return from - std::min(from - floor, detail::most);
}

// The calling thread runs on the stack [low, high) from here on, until the
// object ends on the same thread.
class Running {
public:
    Running(const void* low, const void* high) : before_(detail::request) {
        detail::request = {reinterpret_cast<std::uintptr_t>(low), reinterpret_cast<std::uintptr_t>(high)};
    }
    ~Running() { detail::request = before_; }
    Running(const Running&) = delete;
    Running& operator=(const Running&) = delete;

private:
    Bounds before_;
};

// For tests: chains the calling thread starts take at most `bytes`.
class Narrow {
public:
    explicit Narrow(std::uintptr_t bytes) : before_(detail::most) { detail::most = bytes; }
    ~Narrow() { detail::most = before_; }
    Narrow(const Narrow&) = delete;
    Narrow& operator=(const Narrow&) = delete;

private:
    std::uintptr_t before_;
};

} // namespace neura::util::stack_bounds
