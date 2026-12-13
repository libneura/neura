#pragma once

// Only for the private, frozen-image App worker after opening its two
// runtime descriptors. Do not apply to the standard v1 worker.
#if defined(__linux__) && __has_include(<linux/seccomp.h>) && __has_include(<linux/filter.h>)
#include <cerrno>
#include <cstddef>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace neura::server::confinement {

inline bool restrict_prepared_mux(int channel, int mailbox) {
#if defined(SYS_seccomp) && defined(SECCOMP_FILTER_FLAG_TSYNC) &&     ((defined(__x86_64__) && !defined(__ILP32__)) || defined(__AARCH64EL__))
#ifdef __x86_64__
    constexpr auto architecture = AUDIT_ARCH_X86_64;
#else
    constexpr auto architecture = AUDIT_ARCH_AARCH64;
#endif
    if (channel < 0 || mailbox < 0 || channel == mailbox) return false;
    constexpr sock_filter allow = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    constexpr sock_filter deny = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
    constexpr auto arg = [](unsigned i) { return offsetof(seccomp_data, args) + i * 8; };
    const auto socket_fd = static_cast<unsigned>(channel);
    const auto wake_fd = static_cast<unsigned>(mailbox);
#define NEURA_MUX_ALLOW_SYSCALL(nr) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, nr, 0, 1), allow
#define NEURA_MUX_ONLY_FD(nr, fd) \
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, nr, 0, 4), \
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, arg(0)), \
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, fd, 0, 1), allow, deny
    sock_filter rules[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, architecture, 1, 0), deny,
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        NEURA_MUX_ALLOW_SYSCALL(SYS_exit),
        NEURA_MUX_ALLOW_SYSCALL(SYS_exit_group),
        NEURA_MUX_ALLOW_SYSCALL(SYS_rt_sigreturn),
        NEURA_MUX_ALLOW_SYSCALL(SYS_clock_gettime),
        NEURA_MUX_ALLOW_SYSCALL(SYS_futex),
        NEURA_MUX_ALLOW_SYSCALL(SYS_brk),
        NEURA_MUX_ALLOW_SYSCALL(SYS_munmap),
        NEURA_MUX_ALLOW_SYSCALL(SYS_mremap),
        NEURA_MUX_ALLOW_SYSCALL(SYS_madvise),
        NEURA_MUX_ALLOW_SYSCALL(SYS_close),
#ifdef SYS_poll
        NEURA_MUX_ALLOW_SYSCALL(SYS_poll),
#endif
        NEURA_MUX_ALLOW_SYSCALL(SYS_ppoll),
        NEURA_MUX_ONLY_FD(SYS_read, wake_fd),
        NEURA_MUX_ONLY_FD(SYS_write, wake_fd),
        NEURA_MUX_ONLY_FD(SYS_recvfrom, socket_fd),
        // send() must use the connected peer with no destination address.
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_sendto, 0, 10),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, arg(0)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, socket_fd, 0, 7),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, arg(4)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 5),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, arg(4) + 4),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, arg(5)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 1),
        allow, deny,
        // Only the worker's fixed-size nonblocking anchor entropy.
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getrandom, 0, 8),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, arg(1)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 8, 0, 5),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, arg(1) + 4),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, arg(2)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, GRND_NONBLOCK, 0, 1),
        allow, deny,
        // No file mapping and no executable memory changes.
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_mprotect, 4, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_mmap, 0, 2),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, arg(3)),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, MAP_ANONYMOUS, 1, 0), deny,
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, arg(2)),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, PROT_EXEC, 0, 1), deny, allow,
    };
#undef NEURA_MUX_ONLY_FD
#undef NEURA_MUX_ALLOW_SYSCALL
    sock_fprog program{static_cast<unsigned short>(sizeof(rules) / sizeof(rules[0])), rules};
    if (::syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program) != 0) return false;
    // Verify actual denials rather than inferring from no_new_privs.
    const auto file = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (file >= 0) { (void)::close(file); return false; }
    if (errno != EPERM) return false;
    const auto sock = ::socket(AF_INET, SOCK_STREAM, 0);
    if (sock >= 0) { (void)::close(sock); return false; }
    if (errno != EPERM) return false;
    char path[] = "";
    char* arguments[] = {path, nullptr};
    char* environment[] = {nullptr};
    // An empty pathname cannot execute an executable even without a
    // filter; the expected denial rather than ENOENT proves exec blocked.
    return ::execve(path, arguments, environment) < 0 && errno == EPERM;
#else
    (void)channel; (void)mailbox;
    return false;
#endif
}

} // namespace neura::server::confinement
