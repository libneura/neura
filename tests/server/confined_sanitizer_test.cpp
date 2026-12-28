// Controls for src/server/confined_sanitizer.c, in a build with AddressSanitizer and UndefinedBehaviorSanitizer: a
// wrong dynamic type and a leak are still reported in an ordinary process, also in one without a free descriptor,
// and a process that may not open a pipe runs through with valid objects and still reports a heap overflow and
// a signed overflow. If it may not ask for its signal stack either, it can throw, and the question for that stack is
// answered as before the confinement.
// Each case is a child process of its own, since a report ends the process.
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <sanitizer/asan_interface.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace {

struct Right {
    virtual ~Right() = default;
    virtual int number() { return 1; }
    long value = 3;
};

struct Wrong {
    virtual ~Wrong() = default;
    virtual int number() { return 2; }
    long value = 4;
};

// Out of the compiler's sight, so that it neither folds the read nor keeps a pointer to the leak.
[[gnu::noinline]] long read_as_right(void* object) {
    void* volatile hidden = object;
    return static_cast<Right*>(hidden)->value;
}

// Read before main, and before any constructor of a file linked after this one. A type of its own, since the
// runtime does not ask again about one that it has found to be right.
struct Early {
    virtual ~Early() = default;
    long value = 5;
};

[[gnu::noinline]] long read_early() {
    static Early early;
    Early* volatile hidden = &early;
    return hidden->value;
}

const long read_before_main = read_early();

int open_descriptors() {
    int open = 0;
    for (int descriptor = 0; descriptor < 256; ++descriptor) open += ::fcntl(descriptor, F_GETFD) >= 0 ? 1 : 0;
    return open;
}

[[gnu::noinline]] void leak() {
    void* volatile lost = std::malloc(100);
    if (lost != nullptr) lost = nullptr;
}

[[gnu::noinline]] int read_past_the_end() {
    char* volatile bytes = static_cast<char*>(std::malloc(8));
    char* volatile end = bytes + 8;
    const int read = *end;
    std::free(bytes);
    return read;
}

[[gnu::noinline]] int past_the_largest() {
    volatile int largest = std::numeric_limits<int>::max();
    return largest + 1;
}

[[gnu::noinline]] void throw_one(int value) { throw value; }

bool catches() {
    volatile int value = 7;
    try {
        throw_one(value);
    } catch (const int caught) {
        return caught == 7;
    }
    return false;
}

alignas(16) char signal_stack[64 * 1024];
alignas(16) char other_signal_stack[128 * 1024];

template <std::size_t Size>
stack_t describe(char (&memory)[Size]) {
    stack_t stack{};
    stack.ss_sp = memory;
    stack.ss_size = Size;
    return stack;
}

// The question for this thread's signal stack; its flags are -1 if it is refused or changes the error number.
stack_t ask() {
    stack_t stack{};
    errno = E2BIG;
    if (::sigaltstack(nullptr, &stack) != 0 || errno != E2BIG) stack.ss_flags = -1;
    return stack;
}

bool same(const stack_t& left, const stack_t& right) {
    return left.ss_flags != -1 && left.ss_sp == right.ss_sp && left.ss_size == right.ss_size &&
           left.ss_flags == right.ss_flags;
}

// Whether a call that sets a signal stack is refused, alone and together with the question for the old one.
bool setting_refused() {
    const stack_t stack = describe(other_signal_stack);
    stack_t old{};
    for (stack_t* asked : {static_cast<stack_t*>(nullptr), &old}) {
        errno = 0;
        if (::sigaltstack(&stack, asked) != -1 || errno != EPERM) return false;
    }
    return true;
}

// Refuses two system calls with EPERM, as a confined worker's filter refuses pipe2 and sigaltstack. Everything else
// is allowed here, so that a report still reaches the parent.
void refuse(unsigned first, unsigned second) {
    sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, first, 1, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, second, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    const sock_fprog program{static_cast<unsigned short>(sizeof code / sizeof code[0]), code};
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
        ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) != 0) {
        std::perror("seccomp");
        std::_Exit(2);
    }
}

void use_up_descriptors() {
    while (::dup(STDERR_FILENO) >= 0) {
    }
    if (errno != EMFILE) std::_Exit(2);
}

void confine() { refuse(SYS_pipe2, SYS_sigaltstack); }

stack_t seen_by_handler{};

void ask_in_handler(int) { seen_by_handler = ask(); }

struct Neighbor {
    stack_t before{};
    stack_t after{};
    std::atomic<bool> done{false};
};

// Never ends: at a thread's end the runtime switches its signal stack off, which the filter refuses.
void* confined_neighbor(void* argument) {
    auto& neighbor = *static_cast<Neighbor*>(argument);
    neighbor.before = ask();
    confine();
    neighbor.after = ask();
    neighbor.done = true;
    for (;;) ::pause();
}

// In a confined process a question for the signal stack is answered as the system answered it before.
bool signal_stack_kept(std::string_view name) {
    const stack_t own = describe(signal_stack);
    if (name == "runtime") {
        // The stack that the runtime has set.
        const stack_t before = ask();
        confine();
        return before.ss_flags == 0 && before.ss_sp != nullptr && same(ask(), before) && setting_refused();
    }
    if (name == "own") {
        if (::sigaltstack(&own, nullptr) != 0) return false;
        const stack_t before = ask();
        confine();
        return before.ss_sp == signal_stack && same(ask(), before) && setting_refused() && same(ask(), before);
    }
    if (name == "off") {
        stack_t off = own;
        off.ss_flags = SS_DISABLE;
        if (::sigaltstack(&off, nullptr) != 0) return false;
        const stack_t before = ask();
        confine();
        return before.ss_flags == SS_DISABLE && same(ask(), before);
    }
    if (name == "fork") {
        if (::sigaltstack(&own, nullptr) != 0) return false;
        const stack_t before = ask();
        const pid_t pid = ::fork();
        if (pid == 0) {
            confine();
            std::_Exit(same(ask(), before) ? 0 : 3);
        }
        int status = 0;
        return ::waitpid(pid, &status, 0) == pid && status == 0;
    }
    if (name == "handler") {
        // While a handler runs on the stack, the answer says so.
        struct sigaction action{};
        action.sa_handler = ask_in_handler;
        action.sa_flags = SA_ONSTACK;
        if (::sigaltstack(&own, nullptr) != 0 || ::sigaction(SIGUSR1, &action, nullptr) != 0) return false;
        static_cast<void>(::raise(SIGUSR1));
        const stack_t before = seen_by_handler;
        confine();
        static_cast<void>(::raise(SIGUSR1));
        return before.ss_flags == SS_ONSTACK && same(seen_by_handler, before) && ask().ss_flags == 0;
    }
    if (name == "thread") {
        // Each thread is answered with its own.
        static Neighbor neighbor;
        pthread_t thread{};
        if (::sigaltstack(&own, nullptr) != 0) return false;
        const stack_t before = ask();
        if (::pthread_create(&thread, nullptr, confined_neighbor, &neighbor) != 0) return false;
        while (!neighbor.done) ::usleep(1000);
        confine();
        return neighbor.before.ss_flags == 0 && neighbor.before.ss_sp != before.ss_sp &&
               same(neighbor.after, neighbor.before) && same(ask(), before);
    }
    if (name == "marks") {
        // So a throw clears the marks on that stack, as it does in a process that is not confined.
        if (::sigaltstack(&own, nullptr) != 0) return false;
        confine();
        __asan_poison_memory_region(signal_stack, sizeof signal_stack);
        return catches() && __asan_region_is_poisoned(signal_stack, sizeof signal_stack) == nullptr;
    }
    return false;
}

// Where nothing is replaced: the system's own answer or refusal arrives.
bool signal_stack_untouched(std::string_view name) {
    const stack_t own = describe(signal_stack);
    stack_t old{};
    if (name == "free") {
        if (::sigaltstack(&own, nullptr) != 0) return false;
        stack_t system{};
        return ::syscall(SYS_sigaltstack, nullptr, &system) == 0 && same(ask(), system) && system.ss_sp == signal_stack;
    }
    if (name == "pipes") {
        // A process that may open a pipe is not a confined worker.
        refuse(SYS_sigaltstack, SYS_sigaltstack);
        errno = 0;
        return ::sigaltstack(nullptr, &old) == -1 && errno == EPERM && setting_refused();
    }
    if (name == "error") {
        // Another error than EPERM.
        refuse(SYS_pipe2, SYS_pipe2);
        void* page = ::mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        errno = 0;
        return page != MAP_FAILED && ::sigaltstack(nullptr, static_cast<stack_t*>(page)) == -1 && errno == EFAULT;
    }
    if (name == "autodisarm") {
        // The system switches such a stack off while a handler runs.
        stack_t stack = own;
        stack.ss_flags = static_cast<int>(1U << 31);  // SS_AUTODISARM
        if (::sigaltstack(&stack, nullptr) != 0) return false;
    } else if (name == "unknown") {
        // The runtime sets none here (see main), and this call passes the replacement by.
        if (::syscall(SYS_sigaltstack, &own, nullptr) != 0) return false;
    } else {
        return false;
    }
    confine();
    errno = 0;
    return ::sigaltstack(nullptr, &old) == -1 && errno == EPERM;
}

int child(std::string_view name) {
    if (name.starts_with("confined-")) {
        confine();
        name.remove_prefix(9);
    } else if (name.starts_with("full-")) {
        use_up_descriptors();
        name.remove_prefix(5);
    }
    if (name == "valid") {
        Right right;
        const bool read = read_as_right(&right) == 3;
        leak();
        return read ? 0 : 3;
    }
    if (name == "tidy") {
        // The question whether the process is confined leaves neither a descriptor nor an error number behind.
        Right right;
        const int open = open_descriptors();
        errno = E2BIG;
        const bool read = read_as_right(&right) == 3;
        const bool kept = errno == E2BIG;
        return read && kept && open_descriptors() == open ? 0 : 3;
    }
    if (name == "type") {
        Wrong wrong;
        return read_as_right(&wrong) == 0 ? 3 : 0;
    }
    if (name == "leak") {
        leak();
        return 0;
    }
    if (name == "throw") return catches() ? 0 : 3;
    if (name == "throw-overflow") return catches() && read_past_the_end() == 0 ? 3 : 0;
    if (name.starts_with("stack-kept-")) return signal_stack_kept(name.substr(11)) ? 0 : 3;
    if (name.starts_with("stack-untouched-")) return signal_stack_untouched(name.substr(16)) ? 0 : 3;
    if (name == "overflow") return read_past_the_end() == 0 ? 3 : 0;
    if (name == "arithmetic") return past_the_largest() == 0 ? 3 : 0;
    return 2;
}

int failures = 0;

// Runs one case. `report` empty: it must end with 0 and write nothing; otherwise it must fail with that report.
void expect(const char* program, std::string name, std::string_view report) {
    int ends[2];
    if (::pipe2(ends, O_CLOEXEC) != 0) {
        std::perror("pipe2");
        std::exit(1);
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, ends[1], STDERR_FILENO);
    char* arguments[] = {const_cast<char*>(program), name.data(), nullptr};
    pid_t pid = 0;
    const int error = ::posix_spawn(&pid, program, &actions, nullptr, arguments, environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(ends[1]);
    if (error != 0) {
        std::fprintf(stderr, "cannot start %s: error %d\n", program, error);
        std::exit(1);
    }
    std::string output;
    char buffer[4096];
    for (ssize_t size = 0; (size = ::read(ends[0], buffer, sizeof buffer)) > 0;) {
        output.append(buffer, static_cast<std::size_t>(size));
    }
    ::close(ends[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    const bool clean = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    const bool right = report.empty() ? clean && output.empty() : !clean && output.find(report) != output.npos;
    std::printf("%s %s\n", right ? "ok" : "FAIL", name.c_str());
    if (!right) {
        ++failures;
        std::printf("status %d, expected \"%.*s\", got:\n%s\n", status, static_cast<int>(report.size()), report.data(),
                    output.c_str());
    }
}

}  // namespace

int main(int count, char** arguments) {
    if (count == 2) return child(arguments[1]);
    if (read_before_main != 5) return 1;
    // The cases do not depend on the caller's options.
    ::setenv("ASAN_OPTIONS", "detect_leaks=1", 1);
    ::setenv("UBSAN_OPTIONS", "halt_on_error=1", 1);
    ::unsetenv("LSAN_OPTIONS");
    expect(arguments[0], "type", "does not point to an object of type");
    expect(arguments[0], "full-type", "does not point to an object of type");
    expect(arguments[0], "leak", "LeakSanitizer: detected memory leaks");
    expect(arguments[0], "overflow", "AddressSanitizer: heap-buffer-overflow");
    expect(arguments[0], "arithmetic", "signed integer overflow");
    expect(arguments[0], "tidy", "");
    expect(arguments[0], "confined-valid", "");
    expect(arguments[0], "confined-tidy", "");
    expect(arguments[0], "confined-overflow", "AddressSanitizer: heap-buffer-overflow");
    expect(arguments[0], "confined-arithmetic", "signed integer overflow");
    expect(arguments[0], "throw", "");
    expect(arguments[0], "confined-throw", "");
    expect(arguments[0], "confined-throw-overflow", "AddressSanitizer: heap-buffer-overflow");
    for (const char* name : {"runtime", "own", "off", "fork", "handler", "thread", "marks"}) {
        expect(arguments[0], std::string("stack-kept-") + name, "");
    }
    for (const char* name : {"free", "pipes", "error", "autodisarm"}) {
        expect(arguments[0], std::string("stack-untouched-") + name, "");
    }
    ::setenv("ASAN_OPTIONS", "detect_leaks=1:use_sigaltstack=0", 1);
    expect(arguments[0], "stack-untouched-unknown", "");
    return failures == 0 ? 0 : 1;
}
