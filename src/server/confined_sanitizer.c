/* AddressSanitizer and UndefinedBehaviorSanitizer inside a confined worker.
 *
 * Part of a sanitizer build only: neura_confined_sanitizer() in CMakeLists.txt links it, and refuses any other
 * build.
 *
 * A confined worker's system call filter answers pipe2 with EPERM. UBSan asks through a pipe whether memory is
 * readable before it reads an object's dynamic type, so in such a process it calls a valid object broken and ends
 * the process. LeakSanitizer needs a helper process there, which the filter refuses as well. The filter is not
 * widened for a sanitizer's sake. Instead, functions below stand before the runtime's own: where pipe2 answers
 * EPERM, and only there, UBSan's check of the dynamic type and the search for leaks are left out.
 *
 * AddressSanitizer asks for the signal stack before each throw, to clear its marks there, and ends the process if
 * it gets no answer. The filter refuses that question too. There, and only there, the answer is the stack that the
 * thread last set, which sigaltstack below keeps. The filter refuses to change it, so that is still the stack.
 * A thread cannot start or end there: the runtime then sets its signal stack, is refused and ends the process. The
 * filter lets a confined worker start none.
 *
 * Not found any more: a wrong dynamic type and a leak inside the confined process. Every other check of both
 * sanitizers stays on there, and all of them everywhere else (tests/server/confined_sanitizer_test.cpp). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

#if !defined(__SANITIZE_ADDRESS__)
#error "confined_sanitizer.c belongs to an AddressSanitizer build only"
#endif

typedef void (*type_miss_handler)(void* data, void* pointer, void* hash);

static type_miss_handler miss;
static type_miss_handler miss_abort;

/* Without the runtime's own handlers the check would be off everywhere, unseen: end the process instead. */
__attribute__((constructor)) static void find_handlers(void) {
    static const char message[] = "confined_sanitizer: the sanitizer runtime's type check is not found\n";
    if (miss && miss_abort) return;
    miss = (type_miss_handler)(uintptr_t)dlsym(RTLD_NEXT, "__ubsan_handle_dynamic_type_cache_miss");
    miss_abort = (type_miss_handler)(uintptr_t)dlsym(RTLD_NEXT, "__ubsan_handle_dynamic_type_cache_miss_abort");
    if (miss && miss_abort) return;
    if (write(STDERR_FILENO, message, sizeof message - 1) < 0) _exit(1);
    _exit(1);
}

/* Whether this process may not open a pipe. Any other failure, such as no free descriptor, does not count. */
static int confined(void) {
    int ends[2];
    const int saved = errno;
    int refused = 0;
    if (pipe2(ends, O_CLOEXEC) == 0) {
        close(ends[0]);
        close(ends[1]);
    } else {
        refused = errno == EPERM;
    }
    errno = saved;
    return refused;
}

void __ubsan_handle_dynamic_type_cache_miss(void* data, void* pointer, void* hash);
void __ubsan_handle_dynamic_type_cache_miss_abort(void* data, void* pointer, void* hash);
int __lsan_is_turned_off(void);

void __ubsan_handle_dynamic_type_cache_miss(void* data, void* pointer, void* hash) {
    find_handlers(); /* A static object's constructor may ask before the constructor above has run. */
    if (!confined()) miss(data, pointer, hash);
}

void __ubsan_handle_dynamic_type_cache_miss_abort(void* data, void* pointer, void* hash) {
    find_handlers();
    if (!confined()) miss_abort(data, pointer, hash);
}

/* LeakSanitizer asks this at the end of the process. */
int __lsan_is_turned_off(void) { return confined(); }

/* The signal stack that this thread last set, also by the runtime. A fork copies it, as it copies the stack. */
static _Thread_local stack_t signal_stack;
static _Thread_local int signal_stack_known;

static void keep_signal_stack(const stack_t* stack) {
    /* Any other flag, such as SS_AUTODISARM, lets the system change the stack by itself: nothing is known then. */
    signal_stack_known = stack->ss_flags == 0 || stack->ss_flags == SS_ONSTACK || stack->ss_flags == SS_DISABLE;
    signal_stack = stack->ss_flags == SS_DISABLE ? (stack_t){.ss_flags = SS_DISABLE}
                                                : (stack_t){.ss_sp = stack->ss_sp, .ss_size = stack->ss_size};
}

/* The system decides. Only its EPERM to a mere question in a confined process is replaced, and only if this thread's
 * stack is known; a call that sets a stack fails there as it does without this file. */
int sigaltstack(const stack_t* restrict stack, stack_t* restrict old) {
    const int saved = errno;
    if (syscall(SYS_sigaltstack, stack, old) == 0) {
        if (stack) keep_signal_stack(stack);
        return 0;
    }
    if (errno != EPERM || stack || !old || !signal_stack_known || !confined()) return -1;
    *old = signal_stack;
    if (old->ss_flags == 0 && (uintptr_t)__builtin_frame_address(0) - (uintptr_t)old->ss_sp < old->ss_size) {
        old->ss_flags = SS_ONSTACK; /* The caller runs on it. */
    }
    errno = saved;
    return 0;
}
