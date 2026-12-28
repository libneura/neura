#pragma once

#include <cstddef>

namespace neura::server::http {

// A stack for one request, so that a request that waits leaves its thread to
// others: suspend() goes back to the thread that runs the stack, and a later
// resume(), on that thread or another, goes on behind it.
//
// Code on such a stack may find itself on another thread after suspend().
// It must not hold a mutex there whose owner is checked, nor use the address
// of a thread_local variable (errno included) taken before it. Exceptions
// may be in flight or caught: they stay with the stack.
class RequestStack {
public:
    // Whether this build and process can switch stacks: x86-64 Linux
    // without a hardware shadow stack, which would refuse the switch.
    static bool supported() noexcept;

    // As large as the stack of a thread, with a guard below it. Memory is
    // taken as it is touched. Throws std::system_error.
    RequestStack();
    ~RequestStack();
    RequestStack(const RequestStack&) = delete;
    RequestStack& operator=(const RequestStack&) = delete;

    // Sets the stack up to call `entry(argument)` at the next resume(). Not
    // while a call is under way.
    void prepare(void (*entry)(void*) noexcept, void* argument) noexcept;
    // Runs the call until it suspends or ends; true when it has ended.
    bool resume() noexcept;
    // Gives back the memory of a call that went deep: what lies more than
    // kept_bytes below the top, if the call reached that. Not while a call is
    // under way. A stack that waits for its next request then holds little,
    // and a call that stayed above that point costs one look at one page.
    void trim() noexcept;
    static constexpr std::size_t kept_bytes = std::size_t{128} << 10;
    // For the code of the call: back to the thread in resume().
    void suspend() noexcept;

private:
    struct Switch;
    friend struct Switch;

    // The C++ runtime keeps these per thread: the exceptions being handled
    // and the number in flight. The layout is the Itanium C++ ABI's.
    struct Exceptions {
        void* caught = nullptr;
        unsigned int uncaught = 0;
    };

    void* memory_ = nullptr; // The guard and the stack above it.
    std::size_t size_ = 0;
    std::size_t guard_ = 0;
    void* own_ = nullptr;    // The saved stack pointer of the call,
    void* thread_ = nullptr; // and of the thread in resume().
    void (*entry_)(void*) noexcept = nullptr;
    void* argument_ = nullptr;
    bool ended_ = true;
    Exceptions exceptions_;
    // For the sanitizers.
    void* fake_stack_ = nullptr;
    const void* thread_bottom_ = nullptr;
    std::size_t thread_size_ = 0;
    void* fiber_ = nullptr;
    void* thread_fiber_ = nullptr;
};

} // namespace neura::server::http
