// app::spawn_and_wait: a child does not inherit the signals its parent holds
// back, so an interrupt still ends a desktop packager while `neura package`
// protects a private copy.
#include "app/project.hpp"

#include <csignal>
#include <iostream>

int main() {
    sigset_t held;
    sigemptyset(&held);
    for (const int signal : {SIGHUP, SIGINT, SIGQUIT, SIGTERM}) sigaddset(&held, signal);
    sigprocmask(SIG_BLOCK, &held, nullptr);
    int failures = 0;
    for (const int signal : {SIGHUP, SIGINT, SIGQUIT, SIGTERM}) {
        // The shell signals itself: a held signal would let it exit with 0.
        const auto status = neura::app::spawn_and_wait({"/bin/sh", "-c", "kill -" + std::to_string(signal) + " $$; exit 0"});
        if (status != 128 + signal) {
            std::cerr << "signal " << signal << ": status " << status << '\n';
            ++failures;
        }
    }
    sigset_t after;
    sigprocmask(SIG_BLOCK, nullptr, &after);
    for (const int signal : {SIGHUP, SIGINT, SIGQUIT, SIGTERM})
        if (sigismember(&after, signal) != 1) {
            std::cerr << "signal " << signal << " is no longer held in the parent\n";
            ++failures;
        }
    if (neura::app::spawn_and_wait({"/bin/sh", "-c", "exit 7"}) != 7) ++failures;
    return failures == 0 ? 0 : 1;
}
