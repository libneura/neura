#pragma once

// What the server host does to its own processes beyond the capability
// checks of the runtime (docs/runtime/ServerHost.md, "Process confinement").
// None of it is a sandbox: a worker runs as the host's user, with the host's
// file system view and network, and is held only by its capabilities, its
// environment and the limits below.

#if defined(__linux__)
#include <sys/prctl.h>
#include <sys/resource.h>
#elif defined(__FreeBSD__)
#include <sys/procctl.h>
#include <sys/resource.h>
#elif !defined(_WIN32)
#include <sys/resource.h>
#endif

namespace neura::server::confinement {

// No core files from this process or the processes it starts afterwards
// (they inherit the limit): called by the host when it holds TLS keys or SQL
// passwords.
inline void disable_core_files() {
#ifndef _WIN32
    rlimit none{0, 0};
    (void)::setrlimit(RLIMIT_CORE, &none);
#endif
}

// The host: other processes of its user cannot attach to it or read its
// memory (Linux PR_SET_DUMPABLE 0, which also stops its core dumps; FreeBSD
// PROC_TRACE_CTL). Elsewhere nothing; exec undoes it, so a worker sets its
// own.
inline void protect_host() {
#if defined(__linux__)
    (void)::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
#elif defined(__FreeBSD__)
    int disable = PROC_TRACE_CTL_DISABLE;
    (void)::procctl(P_PID, 0, PROC_TRACE_CTL, &disable);
#endif
}

// A worker or the zygote: it cannot gain privileges through exec (set-user-ID
// files, file capabilities), and with `no_core` (the host holds secrets) it
// is not dumpable. Linux; FreeBSD 14 has PROC_NO_NEW_PRIVS_CTL.
inline void confine_worker(bool no_core) {
#if defined(__linux__)
    (void)::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    if (no_core) (void)::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
#elif defined(__FreeBSD__)
#ifdef PROC_NO_NEW_PRIVS_CTL
    int enable = PROC_NO_NEW_PRIVS_ENABLE;
    (void)::procctl(P_PID, 0, PROC_NO_NEW_PRIVS_CTL, &enable);
#endif
    if (no_core) {
        int disable = PROC_TRACE_CTL_DISABLE;
        (void)::procctl(P_PID, 0, PROC_TRACE_CTL, &disable);
    }
#endif
    if (no_core) disable_core_files();
}

} // namespace neura::server::confinement
