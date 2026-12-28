// Linked with --wrap for getaddrinfo, the start of a thread, the steady clock
// and the timed wait. The real provider enters a deliberately stalled system
// resolver; its caller must return before that worker does.
//
// The provider's deadline counts from the start of the call, also while it
// reads the root certificates and starts the lookup's thread. On a busy machine
// it can pass before the lookup begins, and then none is begun. So the clock
// stands still until the caller waits, and by then the lookup is stuck.
#include "nvm/providers.hpp"
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <netdb.h>
#include <pthread.h>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>

using namespace neura::nvm;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
Clock::time_point real_now() noexcept __asm__("__real__ZNSt6chrono3_V212steady_clock3nowEv");
Clock::time_point test_now() noexcept __asm__("__wrap__ZNSt6chrono3_V212steady_clock3nowEv");
namespace {
int begun = 0; // Threads that the calling thread has started.
std::atomic<int> entered{0};
std::atomic<int> finished{0};
std::atomic<bool> release{false};

// Only the calling thread uses these: a lookup asks for no time.
bool standing = false;
Clock::time_point shown;      // What the clock shows while it stands.
Clock::duration behind{0};    // How far it is behind the real one otherwise.
Clock::duration each_look{0}; // What passes whenever it is asked while it stands.
int lookups_before_wait = 0;  // How many lookups are stuck before the caller's wait begins.

void before_wait() {
    if (!standing) return;
    while (entered < lookups_before_wait) std::this_thread::sleep_for(1ms);
    behind = real_now() - shown;
    standing = false;
}

HostValue text(std::string bytes) { return {0, std::move(bytes), {}}; }
HostValue number(std::uint64_t value) { return {value, {}, {}}; }
// One call with a deadline of 20 ms, which must end by it.
bool bounded_connect(int lookups, Clock::duration look = 0ms) {
    StringSink out, err;
    StringSource in("");
    Capabilities capabilities;
    capabilities.net = true;
    StandardServices services(out, err, in, capabilities);
    HostRegistry registry;
    services.register_all(registry);
    auto* connect = registry.find("neura.net.tls.connect", 1);
    lookups_before_wait = lookups;
    each_look = look;
    shown = Clock::now();
    standing = true;
    const auto started = shown;
    const auto answer = connect->invoke(HostRequest{0, 0, {text("deadline.test"), number(443), number(20'000'000),
        text("deadline.test"), HostValue{}, text("")}});
    const auto passed = Clock::now() - started;
    standing = false;
    return !answer.success && answer.value.bits == host_error::timed_out && passed >= 20ms && passed < 500ms;
}
}
Clock::time_point test_now() noexcept {
    if (!standing) return real_now() - behind;
    shown += each_look;
    return shown;
}
extern "C" int __real_getaddrinfo(const char*, const char*, const addrinfo*, addrinfo**);
extern "C" int __wrap_getaddrinfo(const char* host, const char* service, const addrinfo* hints, addrinfo** output) {
    if (std::strcmp(host, "deadline.test") != 0) return __real_getaddrinfo(host, service, hints, output);
    ++entered;
    while (!release.load()) std::this_thread::sleep_for(1ms);
    ++finished;
    return EAI_AGAIN;
}
extern "C" int __real_pthread_create(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
extern "C" int __wrap_pthread_create(pthread_t* thread, const pthread_attr_t* attributes, void* (*run)(void*), void* argument) {
    ++begun;
    return __real_pthread_create(thread, attributes, run, argument);
}
#ifdef _GLIBCXX_USE_PTHREAD_COND_CLOCKWAIT
extern "C" int __real_pthread_cond_clockwait(pthread_cond_t*, pthread_mutex_t*, clockid_t, const timespec*);
extern "C" int __wrap_pthread_cond_clockwait(pthread_cond_t* condition, pthread_mutex_t* mutex, clockid_t clock, const timespec* until) {
    if (clock != CLOCK_MONOTONIC) return __real_pthread_cond_clockwait(condition, mutex, clock, until);
    before_wait();
    const auto real = std::chrono::seconds(until->tv_sec) + std::chrono::nanoseconds(until->tv_nsec) + behind;
    const auto seconds = std::chrono::floor<std::chrono::seconds>(real);
    const timespec shifted{static_cast<time_t>(seconds.count()), static_cast<long>((real - seconds).count())};
    return __real_pthread_cond_clockwait(condition, mutex, clock, &shifted);
}
#else
#error "this C++ library waits in another way: before_wait() must run there"
#endif
int main() {
    const auto stuck = [](int lookups) { return begun == lookups && entered == lookups && finished == 0; };
    const auto fail = [](const char* reason) { std::cerr << reason << '\n'; return 1; };
    // Every look at the clock takes the whole deadline: it has passed before
    // the call could begin its lookup.
    if (!bounded_connect(0, 20ms) || !stuck(0)) return fail("a call past its deadline began a lookup");
    // Each of these waits for a lookup of its own, which is stuck.
    constexpr int slots = 4;
    for (int own = 1; own <= slots; ++own)
        if (!bounded_connect(own) || !stuck(own)) return fail("DNS escaped its caller deadline");
    // This one waits for a slot, and gives up before it has one.
    if (!bounded_connect(slots) || !stuck(slots)) return fail("a call that waits for a resolver escaped its deadline");
    // Outstanding parent workers must not leave the forked child holding
    // permanently busy resolver slots or a mutex owned by a vanished thread.
    const auto child = ::fork();
    if (child < 0) return fail("fork failed");
    if (child == 0) {
        ::alarm(10); // The limit of the whole test, which ends the parent only.
        begun = entered = 0;
        if (!bounded_connect(1) || !stuck(1)) _exit(1);
        release = true;
        while (finished != 1) std::this_thread::sleep_for(1ms);
        _exit(0);
    }
    int status = 0;
    if (::waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        release = true;
        return fail("child inherited the parent's blocked resolver");
    }
    release = true;
    while (finished != slots) std::this_thread::sleep_for(1ms);
    std::cout << "PASS DNS deadline, bounded worker count, fork recovery\n";
}
