#include "server/request_stack.hpp"
#include "util/stack_bounds.hpp"

#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
#define NEURA_REQUEST_STACKS 1
#endif

#ifdef NEURA_REQUEST_STACKS

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cxxabi.h>
#include <pthread.h>
#include <sys/mman.h>
#include <system_error>
#include <unistd.h>
#include <utility>

#if defined(__SANITIZE_ADDRESS__)
#define NEURA_STACK_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define NEURA_STACK_ASAN 1
#endif
#endif
#if defined(__SANITIZE_THREAD__)
#define NEURA_STACK_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define NEURA_STACK_TSAN 1
#endif
#endif
#ifdef NEURA_STACK_ASAN
#include <sanitizer/common_interface_defs.h>
#endif
#ifdef NEURA_STACK_TSAN
#include <sanitizer/tsan_interface.h>
#endif

// neura_switch_stack(save, to): keeps what the System V ABI has a call keep
// (six registers and the floating-point control words) on the current stack,
// stores its pointer in *save and goes on with what `to` had kept.
// neura_start_stack: the first return of a prepared stack comes here.
asm(R"(
    .pushsection .text
    .p2align 4
    .globl neura_switch_stack
    .hidden neura_switch_stack
    .type neura_switch_stack, @function
neura_switch_stack:
    .cfi_startproc
    endbr64
    pushq %rbp
    .cfi_adjust_cfa_offset 8
    .cfi_rel_offset %rbp, 0
    pushq %rbx
    .cfi_adjust_cfa_offset 8
    .cfi_rel_offset %rbx, 0
    pushq %r12
    .cfi_adjust_cfa_offset 8
    .cfi_rel_offset %r12, 0
    pushq %r13
    .cfi_adjust_cfa_offset 8
    .cfi_rel_offset %r13, 0
    pushq %r14
    .cfi_adjust_cfa_offset 8
    .cfi_rel_offset %r14, 0
    pushq %r15
    .cfi_adjust_cfa_offset 8
    .cfi_rel_offset %r15, 0
    subq $8, %rsp
    .cfi_adjust_cfa_offset 8
    stmxcsr (%rsp)
    fnstcw 4(%rsp)
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    ldmxcsr (%rsp)
    fldcw 4(%rsp)
    addq $8, %rsp
    .cfi_adjust_cfa_offset -8
    popq %r15
    .cfi_adjust_cfa_offset -8
    .cfi_restore %r15
    popq %r14
    .cfi_adjust_cfa_offset -8
    .cfi_restore %r14
    popq %r13
    .cfi_adjust_cfa_offset -8
    .cfi_restore %r13
    popq %r12
    .cfi_adjust_cfa_offset -8
    .cfi_restore %r12
    popq %rbx
    .cfi_adjust_cfa_offset -8
    .cfi_restore %rbx
    popq %rbp
    .cfi_adjust_cfa_offset -8
    .cfi_restore %rbp
    ret
    .cfi_endproc
    .size neura_switch_stack, .-neura_switch_stack

    .p2align 4
    .globl neura_start_stack
    .hidden neura_start_stack
    .type neura_start_stack, @function
neura_start_stack:
    .cfi_startproc
    .cfi_undefined %rip
    endbr64
    movq %r12, %rdi
    xorl %ebp, %ebp
    call *%r13
    ud2
    .cfi_endproc
    .size neura_start_stack, .-neura_start_stack
    .popsection
)");

extern "C" {
[[gnu::visibility("hidden")]] void neura_switch_stack(void** save, void* to) noexcept;
[[gnu::visibility("hidden")]] void neura_start_stack() noexcept;
}

namespace neura::server::http {
namespace {

// Not instrumented: its frames are left by the switch, not by a return.
#if defined(__clang__)
#define NEURA_NOT_SANITIZED __attribute__((noinline, no_sanitize("address", "thread", "undefined")))
#else
#define NEURA_NOT_SANITIZED __attribute__((noinline, no_sanitize("address", "thread", "undefined")))
#endif

struct Sizes {
    std::size_t stack = std::size_t{8} << 20;
    std::size_t guard = std::size_t{64} << 10;
};

// Native code bounds its depth by the stack it runs on (util/stack_bounds.hpp).
Sizes sizes() {
    Sizes sizes;
    pthread_attr_t attributes;
    if (::pthread_getattr_default_np(&attributes) == 0) {
        std::size_t stack = 0;
        std::size_t guard = 0;
        if (::pthread_attr_getstacksize(&attributes, &stack) == 0 && stack != 0) sizes.stack = stack;
        if (::pthread_attr_getguardsize(&attributes, &guard) == 0) sizes.guard = std::max(sizes.guard, guard);
        ::pthread_attr_destroy(&attributes);
    }
    const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    sizes.stack = (sizes.stack + page - 1) / page * page;
    sizes.guard = (sizes.guard + page - 1) / page * page;
    return sizes;
}

} // namespace

struct RequestStack::Switch {
    // To the call, from the thread in resume().
    NEURA_NOT_SANITIZED static void in(RequestStack& stack) noexcept {
#ifdef NEURA_STACK_ASAN
        void* fake = nullptr;
        __sanitizer_start_switch_fiber(&fake, static_cast<char*>(stack.memory_) + stack.guard_, stack.size_ - stack.guard_);
#endif
#ifdef NEURA_STACK_TSAN
        stack.thread_fiber_ = __tsan_get_current_fiber();
        __tsan_switch_to_fiber(stack.fiber_, 0);
#endif
        neura_switch_stack(&stack.thread_, stack.own_);
#ifdef NEURA_STACK_ASAN
        __sanitizer_finish_switch_fiber(fake, nullptr, nullptr);
#endif
    }

    // From the call to the thread in resume(). `last`: the call has ended.
    NEURA_NOT_SANITIZED static void out(RequestStack& stack, [[maybe_unused]] bool last) noexcept {
#ifdef NEURA_STACK_ASAN
        __sanitizer_start_switch_fiber(last ? nullptr : &stack.fake_stack_, stack.thread_bottom_, stack.thread_size_);
#endif
#ifdef NEURA_STACK_TSAN
        __tsan_switch_to_fiber(stack.thread_fiber_, 0);
#endif
        neura_switch_stack(&stack.own_, stack.thread_);
        arrived(stack);
    }

    NEURA_NOT_SANITIZED static void arrived([[maybe_unused]] RequestStack& stack) noexcept {
#ifdef NEURA_STACK_ASAN
        __sanitizer_finish_switch_fiber(stack.fake_stack_, &stack.thread_bottom_, &stack.thread_size_);
        stack.fake_stack_ = nullptr;
#endif
    }

    [[noreturn]] NEURA_NOT_SANITIZED static void main(RequestStack* stack) noexcept {
        arrived(*stack);
        stack->entry_(stack->argument_);
        stack->ended_ = true;
        out(*stack, true);
        __builtin_unreachable();
    }
};

bool RequestStack::supported() noexcept {
    // rdsspq leaves its operand alone where there is no shadow stack.
    std::uint64_t shadow = 0;
    asm volatile("rdsspq %0" : "+r"(shadow));
    return shadow == 0;
}

RequestStack::RequestStack() {
    static const Sizes wanted = sizes();
    guard_ = wanted.guard;
    size_ = wanted.stack + wanted.guard;
    memory_ = ::mmap(nullptr, size_, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK | MAP_NORESERVE, -1, 0);
    if (memory_ == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "map a request's stack");
    if (::mprotect(static_cast<char*>(memory_) + guard_, wanted.stack, PROT_READ | PROT_WRITE) != 0) {
        const int error = errno;
        ::munmap(memory_, size_);
        throw std::system_error(error, std::generic_category(), "map a request's stack");
    }
    // A huge page would give every waiting request 2 MiB.
    (void)::madvise(memory_, size_, MADV_NOHUGEPAGE);
#ifdef NEURA_STACK_TSAN
    fiber_ = __tsan_create_fiber(0);
#endif
}

RequestStack::~RequestStack() {
#ifdef NEURA_STACK_TSAN
    __tsan_destroy_fiber(fiber_);
#endif
    ::munmap(memory_, size_);
}

void RequestStack::prepare(void (*entry)(void*) noexcept, void* argument) noexcept {
    entry_ = entry;
    argument_ = argument;
    ended_ = false;
    // What neura_switch_stack() takes off: the control words, r15, r14, r13,
    // r12, rbx, rbp and the return address, below a 16-byte boundary.
    auto* const top = reinterpret_cast<std::uint64_t*>(static_cast<char*>(memory_) + size_);
    auto* const frame = top - 8;
    std::uint32_t mxcsr = 0;
    std::uint16_t control = 0;
    asm volatile("stmxcsr %0" : "=m"(mxcsr));
    asm volatile("fnstcw %0" : "=m"(control));
    frame[0] = mxcsr | (std::uint64_t{control} << 32);
    frame[1] = 0;
    frame[2] = 0;
    frame[3] = reinterpret_cast<std::uint64_t>(&Switch::main);
    frame[4] = reinterpret_cast<std::uint64_t>(this);
    frame[5] = 0;
    frame[6] = 0;
    frame[7] = reinterpret_cast<std::uint64_t>(&neura_start_stack);
    own_ = frame;
}

bool RequestStack::resume() noexcept {
    auto& thread = *static_cast<Exceptions*>(static_cast<void*>(abi::__cxa_get_globals()));
    std::swap(thread, exceptions_);
    // For the chains of native calls the request makes on this stack.
    const util::stack_bounds::Running running(static_cast<char*>(memory_) + guard_, static_cast<char*>(memory_) + size_);
    Switch::in(*this);
    std::swap(thread, exceptions_);
    return ended_;
}

void RequestStack::suspend() noexcept { Switch::out(*this, false); }

// A chain of native calls leaves a return address at least every 2 KiB, so
// the page below the kept part shows whether one came past it. (Code that
// leaves a whole page untouched can hide from this: its memory then stays
// until a later call is seen.) Reading a page that was never written takes no
// memory of its own.
//
// The price: a request that went deep pays for giving the memory back and for
// taking it again, page by page, when the next one goes as deep. Idle stacks
// stay small for it.
NEURA_NOT_SANITIZED void RequestStack::trim() noexcept {
    const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    if (size_ - guard_ < kept_bytes + page || kept_bytes % page != 0) return;
    auto* const kept = static_cast<char*>(memory_) + size_ - kept_bytes;
    // Every word of it, two at a time (SSE2, which x86-64 always has).
    typedef std::uint64_t Pair __attribute__((vector_size(16), may_alias));
    const auto* const looked = reinterpret_cast<const Pair*>(kept - page);
    Pair any{};
    for (std::size_t i = 0; i < page / sizeof(Pair); i += 8) {
        any |= looked[i] | looked[i + 1] | looked[i + 2] | looked[i + 3] | looked[i + 4] | looked[i + 5] | looked[i + 6] | looked[i + 7];
    }
    if ((any[0] | any[1]) == 0) return;
    auto* const low = static_cast<char*>(memory_) + guard_;
    (void)::madvise(low, static_cast<std::size_t>(kept - low), MADV_DONTNEED);
}

} // namespace neura::server::http

#else

#include <system_error>

namespace neura::server::http {

bool RequestStack::supported() noexcept { return false; }
RequestStack::RequestStack() {
    throw std::system_error(std::make_error_code(std::errc::function_not_supported), "a request's stack");
}
RequestStack::~RequestStack() = default;
void RequestStack::prepare(void (*)(void*) noexcept, void*) noexcept {}
bool RequestStack::resume() noexcept { return true; }
void RequestStack::suspend() noexcept {}
void RequestStack::trim() noexcept {}

} // namespace neura::server::http

#endif
