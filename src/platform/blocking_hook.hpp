#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <span>

namespace neura::platform {

using WaitClock = std::chrono::steady_clock;

enum class Waited {
    Ready,
    TimedOut,
    NotHere, // Nothing was waited for: the caller waits on its own thread.
};

// One of several waits: `descriptor` is ready for `events` (as for poll) or
// has failed.
struct DescriptorWait {
    int descriptor = -1;
    short events = 0;
    // The caller expects that no event loop knows the descriptor yet: it was
    // opened since the last wait. Only a hint, which saves a system call.
    bool fresh = false;
};

// What a thread that serves connections from an event loop does about the
// waits of a request (server/http_reactor.hpp). Other threads have no hook,
// and may wait as they like.
//
// A request may have a stack of its own (server/request_stack.hpp). The two
// waits below then take it off its thread, and it may go on on another: the
// caller must hold no mutex whose owner is checked, and nothing that belongs
// to a thread, the address of errno or of another thread_local included.
class BlockingHook {
public:
    // Before the thread waits: hands the loop to another thread. The
    // request then stays on this one to its end.
    virtual void before_blocking() noexcept = 0;

    // Waits until `descriptor` is ready for `events` (as for poll) or has
    // failed, without a thread. No other request may wait for it meanwhile.
    virtual Waited wait_descriptor(int descriptor, short events, WaitClock::time_point until) noexcept {
        (void)descriptor, (void)events, (void)until;
        return Waited::NotHere;
    }

    // The same for any of `waits`, or with none of them for the time alone.
    // Ready only says that it is worth looking at them all again: it does not
    // tell which one, and an earlier wait of the request may have caused it.
    virtual Waited wait_descriptors(std::span<const DescriptorWait> waits, WaitClock::time_point until) noexcept {
        (void)waits, (void)until;
        return Waited::NotHere;
    }

    // A wait for unpark(), without a thread. prepare_park() forgets an
    // earlier unpark(); false: this hook cannot wait. unpark() comes from
    // any thread, between prepare_park() and the end of the wait or, once
    // too often, before the next prepare_park().
    virtual bool prepare_park() noexcept { return false; }
    virtual Waited park(WaitClock::time_point until) noexcept { return (void)until, Waited::NotHere; }
    virtual void unpark() noexcept {}

protected:
    ~BlockingHook() = default;
};

inline constinit thread_local BlockingHook* blocking_hook = nullptr;

// This thread's hook, looked up at each call: a request that has waited may
// have changed its thread, and a compiler may keep the address of a
// thread_local variable for a whole function.
#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline)
#else
[[gnu::noinline]]
#endif
inline BlockingHook* current_blocking_hook() noexcept { return blocking_hook; }

// Called before a wait of unknown length on this thread: a socket that is
// not ready, a lock or slot another request holds, a blocking host service.
// Cheap when there is nothing to do, and safe to call more than once.
inline void before_blocking() noexcept {
    if (auto* hook = current_blocking_hook()) hook->before_blocking();
}

inline Waited wait_descriptor(int descriptor, short events, WaitClock::time_point until) noexcept {
    auto* hook = current_blocking_hook();
    return hook == nullptr ? Waited::NotHere : hook->wait_descriptor(descriptor, events, until);
}

inline Waited wait_descriptors(std::span<const DescriptorWait> waits, WaitClock::time_point until) noexcept {
    auto* hook = current_blocking_hook();
    return hook == nullptr ? Waited::NotHere : hook->wait_descriptors(waits, until);
}

// Where one request waits for another thread to change what `mutex` guards:
// a condition variable with one waiter, which needs no thread meanwhile where
// the hook allows it. Both calls are made with the mutex held; notify() does
// not touch the point once the mutex is released, so the waiter may then
// destroy it.
class WaitPoint {
public:
    void notify() noexcept {
        if (parked_ != nullptr) parked_->unpark();
        else wake_.notify_one();
    }

    // Until notify(), at most until `until`; may also return early.
    void wait_until(std::unique_lock<std::mutex>& lock, WaitClock::time_point until) {
        auto* hook = current_blocking_hook();
        if (hook != nullptr && hook->prepare_park()) {
            parked_ = hook;
            lock.unlock(); // Not across the wait: another thread may end it.
            (void)hook->park(until);
            lock.lock();
            parked_ = nullptr;
            return;
        }
        if (hook != nullptr) hook->before_blocking();
        wake_.wait_until(lock, until);
    }

private:
    std::condition_variable wake_;
    BlockingHook* parked_ = nullptr;
};

} // namespace neura::platform
