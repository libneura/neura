#pragma once

namespace neura::platform {

// What a thread that serves connections from an event loop does before it
// waits: hands the loop to another thread (server/http_reactor.hpp). Other threads
// have no hook, and may wait as they like.
class BlockingHook {
public:
    virtual void before_blocking() noexcept = 0;

protected:
    ~BlockingHook() = default;
};

inline constinit thread_local BlockingHook* blocking_hook = nullptr;

// Called before a wait of unknown length on this thread: a socket that is
// not ready, a lock or slot another request holds, a blocking host service.
// Cheap when there is nothing to do, and safe to call more than once.
inline void before_blocking() noexcept {
    if (auto* hook = blocking_hook) hook->before_blocking();
}

} // namespace neura::platform
