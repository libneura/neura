#pragma once

// How each child of this test program ended. The owner of a worker reaps it
// on a thread of its own and keeps only whether it ended well, so a worker
// that trapped looks the same afterwards as one that something else ended.
// This definition of waitpid() comes before the C library's in the program
// and keeps the status of every child it reaps, so only one source file of a
// program may include this.

#include <cerrno>
#include <csignal>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <utility>

namespace neura::testing {
inline std::mutex reaped_statuses_lock;
inline std::map<pid_t, int> reaped_statuses;

inline std::string describe_exit(std::optional<int> status) {
    if (!status) return "was not reaped";
    if (WIFEXITED(*status)) return "exited with " + std::to_string(WEXITSTATUS(*status));
    if (WIFSIGNALED(*status)) return "was ended by signal " + std::to_string(WTERMSIG(*status));
    return "ended with status " + std::to_string(*status);
}

inline std::optional<int> exit_status(pid_t pid) {
    const std::lock_guard lock(reaped_statuses_lock);
    const auto known = reaped_statuses.find(pid);
    return known == reaped_statuses.end() ? std::nullopt : std::optional(known->second);
}

// A prepared worker leaves with 70 when its program trapped, and a
// sanitizer's report with another code.
inline void expect_trapped_worker(pid_t pid, const char* what) {
    const auto status = exit_status(pid);
    if (!status || !WIFEXITED(*status) || WEXITSTATUS(*status) != 70)
        throw std::runtime_error(std::string(what) + ": the worker " + describe_exit(status) + ", not with 70 as after a trap");
}

// The owner of a scoped stream does not wait for a worker whose program has
// trapped: it stops the worker as soon as it hears of it.
inline void expect_trapped_or_stopped_worker(pid_t pid, const char* what) {
    const auto status = exit_status(pid);
    if (status && WIFSIGNALED(*status) && WTERMSIG(*status) == SIGKILL) return;
    expect_trapped_worker(pid, what);
}
} // namespace neura::testing

extern "C" pid_t waitpid(pid_t pid, int* status, int options) {
    int own = 0;
    const auto reaped = ::wait4(pid, &own, options, nullptr);
    if (reaped > 0) {
        const auto error = errno;
        const std::lock_guard lock(neura::testing::reaped_statuses_lock);
        neura::testing::reaped_statuses[reaped] = own;
        errno = error;
    }
    if (status && reaped > 0) *status = own;
    return reaped;
}
