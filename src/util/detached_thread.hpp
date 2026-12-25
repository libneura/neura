#pragma once

// A thread that nobody joins.
//
// On POSIX systems the thread is created detached: a thread may end at any
// time, and a separate call to detach it would name one that is already gone.

#ifdef _WIN32
#include <thread>
#else
#include <pthread.h>

#include <memory>
#include <system_error>
#endif

#include <functional>
#include <type_traits>
#include <utility>

namespace neura::util {

// Runs `work` once on a thread of its own with the default stack, and destroys
// it there. Throws std::system_error when no thread can be started, as
// std::thread does; `work` has then been destroyed without a call. An
// exception that leaves `work` ends the process.
template <class Work> void start_detached(Work&& work) {
#ifdef _WIN32
    std::thread(std::forward<Work>(work)).detach();
#else
    using Owned = std::decay_t<Work>;
    auto owned = std::make_unique<Owned>(std::forward<Work>(work));
    pthread_attr_t attributes;
    int error = ::pthread_attr_init(&attributes);
    if (error == 0) {
        error = ::pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        pthread_t thread;
        if (error == 0) {
            error = ::pthread_create(
                &thread, &attributes,
                [](void* argument) noexcept -> void* {
                    const std::unique_ptr<Owned> mine(static_cast<Owned*>(argument));
                    std::invoke(std::move(*mine));
                    return nullptr;
                },
                owned.get());
        }
        ::pthread_attr_destroy(&attributes);
    }
    if (error != 0) throw std::system_error(error, std::generic_category(), "cannot start a thread");
    // The thread owns the work now, and may have ended already.
    (void)owned.release();
#endif
}

} // namespace neura::util
