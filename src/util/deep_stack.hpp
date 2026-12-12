#pragma once

// Exceptions that leave a deep stack under AddressSanitizer.
//
// Before a call that does not return, such as a throw or the unwinder's
// resumption at the end of each frame's cleanup, the sanitizer clears the
// poison of the stack from just below that call to the top of the thread's
// stack. It does not when that spans more than 64 MiB: it warns that it is
// ignoring __asan_handle_no_return, and the poison that the frames being
// unwound leave behind is reported as a stack-buffer-overflow as soon as the
// sanitizer's own code writes over it. The compiler's thread is deeper than
// that at its nesting limits (docs/lang/CoreLanguage.md, "Limits").
//
// So while an exception leaves a deep stack, the thread tells the sanitizer,
// through its fiber interface, that its stack is a window from 1 MiB below
// the current frame to 48 MiB above it, and moves the window up as frames
// are left: a Diagnostic when it is made, and the nesting guards' levels as
// they are left, whether an exception unwinds them or a catch deep in the
// stack ended it. The sanitizer then clears what it unwinds as it does on a
// shallow stack. The window becomes the thread's real bounds again near the
// top, and at the catch that ends a nesting error. A build without AddressSanitizer does nothing; the
// sanitized builds the project runs are on Linux (pthread_getattr_np).

#include <cstddef>

#if defined(__SANITIZE_ADDRESS__)
#define NEURA_ADDRESS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define NEURA_ADDRESS_SANITIZER 1
#endif
#endif

#ifdef NEURA_ADDRESS_SANITIZER
#include <pthread.h>
#include <sanitizer/common_interface_defs.h>

#include <cstdint>
#endif

namespace neura::deep_stack {

#ifdef NEURA_ADDRESS_SANITIZER
// The bounds of this thread's stack, as the C library reports them. The
// tools are several shared libraries, each with its own copy of these
// variables, so each finds the bounds itself. `high` is the top of the
// window when one is set.
inline thread_local std::uintptr_t low = 0;
inline thread_local std::uintptr_t top = 0;
inline thread_local std::uintptr_t high = 0;

inline bool known() {
    if (top != 0) return true;
    pthread_attr_t attributes;
    if (::pthread_getattr_np(::pthread_self(), &attributes) != 0) return false;
    void* address = nullptr;
    std::size_t bytes = 0;
    const bool found = ::pthread_attr_getstack(&attributes, &address, &bytes) == 0;
    ::pthread_attr_destroy(&attributes);
    if (!found) return false;
    low = reinterpret_cast<std::uintptr_t>(address);
    top = low + bytes;
    return true;
}

inline void bounds(std::uintptr_t bottom, std::uintptr_t up) {
    void* fake = nullptr;
    __sanitizer_start_switch_fiber(&fake, reinterpret_cast<const void*>(bottom), up - bottom);
    __sanitizer_finish_switch_fiber(fake, nullptr, nullptr);
}

// The window is 49 MiB, under the sanitizer's 64, and moves up when the
// frame is within 24 MiB of its top. Within 48 MiB of the real top, the real
// bounds serve.
inline void window(std::uintptr_t here) {
    constexpr std::uintptr_t below = std::uintptr_t{1} << 20;
    constexpr std::uintptr_t above = std::uintptr_t{48} << 20;
    if (top - here <= above) {
        if (high != 0) {
            high = 0;
            bounds(low, top);
        }
        return;
    }
    high = here + above;
    bounds(here - below, high);
}

// The machine stack's current frame: a local's address may be on the
// sanitizer's fake stack instead.
inline std::uintptr_t frame() { return reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0)); }

// Before a throw.
inline void prepare_unwind() {
    const auto here = frame();
    if (high != 0 || (known() && top - here > (std::uintptr_t{48} << 20))) window(here);
}

// In a guard's destructor: moves the window up as frames are left, while an
// exception unwinds them and after a catch deep in the stack, and gives back
// the real bounds near the top.
inline void leave() {
    if (high == 0) return;
    const auto here = frame();
    if (here + (std::uintptr_t{24} << 20) > high) window(here);
}

// Where the unwinding ends: the thread's real bounds again.
inline void finish_unwind() {
    if (high == 0) return;
    high = 0;
    bounds(low, top);
}
#else
inline void prepare_unwind() {}
inline void leave() {}
inline void finish_unwind() {}
#endif

} // namespace neura::deep_stack
