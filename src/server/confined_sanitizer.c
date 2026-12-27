/* AddressSanitizer and UndefinedBehaviorSanitizer inside a confined worker.
 *
 * Part of a sanitizer build only: neura_confined_sanitizer() in CMakeLists.txt links it, and refuses any other
 * build.
 *
 * A confined worker's system call filter answers pipe2 with EPERM. UBSan asks through a pipe whether memory is
 * readable before it reads an object's dynamic type, so in such a process it calls a valid object broken and ends
 * the process. LeakSanitizer needs a helper process there, which the filter refuses as well. The filter is not
 * widened for a sanitizer's sake. Instead, the two functions below stand before the runtime's own: where pipe2
 * answers EPERM, and only there, UBSan's check of the dynamic type and the search for leaks are left out.
 *
 * Not found any more: a wrong dynamic type and a leak inside the confined process. Every other check of both
 * sanitizers stays on there, and all of them everywhere else (tests/server/confined_sanitizer_test.cpp). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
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
