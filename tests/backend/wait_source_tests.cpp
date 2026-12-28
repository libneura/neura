#include "nvm/driver.hpp"
#include "nvm/providers.hpp"
#include "platform/blocking_hook.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

#ifdef _WIN32
#include "platform/windows.hpp"
#else
#include <fcntl.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/io_uring.h>
#include <sys/syscall.h>
#endif
#endif

namespace {

using namespace neura::nvm;
using namespace std::chrono_literals;

void check(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

class Clock final : public TaskClock {
public:
    std::int64_t now() override { return time; }
    void wait_until(std::int64_t deadline) override { time = std::max(time, deadline); }
    bool virtual_time() const override { return true; }

    std::int64_t time = 0;
};

class LiveClock final : public TaskClock {
public:
    std::int64_t now() override {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start_).count();
    }
    void wait_until(std::int64_t deadline) override { std::this_thread::sleep_until(start_ + std::chrono::nanoseconds(deadline)); }

private:
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

HostCompletion value(std::uint64_t bits) { return HostCompletion::ok(HostValue{bits, {}, {}}); }

void completed(const std::vector<PendingRequests::Done>& done, std::uint64_t sequence, std::uint64_t bits,
               bool cancelled = false) {
    check(done.size() == 1 && done[0].sequence == sequence && done[0].completion.success &&
          done[0].completion.value.bits == bits && done[0].cancelled == cancelled, "wrong completion");
}

PendingOperation with_source(WaitSource wait_source) {
    PendingOperation operation;
    operation.wait_source = std::move(wait_source);
    return operation;
}

// An event loop that cannot wait for a request: it only counts how often a
// request would have taken its thread.
struct CountingHook final : neura::platform::BlockingHook {
    CountingHook() { neura::platform::blocking_hook = this; }
    ~CountingHook() { neura::platform::blocking_hook = nullptr; }
    void before_blocking() noexcept override { ++given_away; }
    int given_away = 0;
};

// A run whose timer is due does not wait, so it keeps its event loop.
void due_time_keeps_the_event_loop() {
    LiveClock clock;
    PendingRequests pending(clock);
    CountingHook hook;
    check(pending.wait(clock.now()).empty(), "a timer completed a request");
    check(hook.given_away == 0, "a timer that was due gave the event loop away");
    int attempts = 0;
    PendingOperation polled;
    polled.attempt = [&](bool cancelled) -> std::optional<HostCompletion> {
        ++attempts;
        if (cancelled) return value(0);
        return std::nullopt;
    };
    pending.add(1, std::move(polled), false);
    check(pending.wait(clock.now()).empty() && attempts > 0, "a request was not looked at when a timer was due");
    check(hook.given_away == 0, "a due timer beside a request gave the event loop away");
    const auto later = clock.now() + 2'000'000;
    while (clock.now() < later) check(pending.wait(later).empty(), "the request completed early");
    check(hook.given_away > 0, "a wait on the thread kept the event loop");
}

void polled_and_external() {
    Clock clock;
    PendingRequests pending(clock);
    int attempts = 0;
    PendingOperation polled;
    polled.attempt = [&](bool) -> std::optional<HostCompletion> {
        if (++attempts == 2) return value(7);
        return std::nullopt;
    };
    pending.add(1, std::move(polled), false);
    check(pending.poll().empty() && attempts == 1, "default wait missed a check");
    completed(pending.poll(), 1, 7);

    const auto signal = std::make_shared<ExternalSignal>();
    auto external = with_source(ExternalWait{signal});
    attempts = 0;
    external.attempt = [&](bool) -> std::optional<HostCompletion> {
        ++attempts;
        if (attempts == 2) {
            // Readiness received during an unsuccessful attempt survives for the next check.
            signal->signal();
        }
        if (attempts == 3) return value(8);
        return std::nullopt;
    };
    pending.add(2, std::move(external), false);
    check(pending.poll().empty() && attempts == 0, "unsignaled external wait ran");
    signal->signal();
    signal->signal();
    check(pending.poll().empty() && attempts == 1, "external signal missed its check");
    check(pending.poll().empty() && attempts == 1, "unsuccessful attempt did not consume coalesced signals");
    signal->signal();
    check(pending.poll().empty() && attempts == 2, "external operation did not rearm");
    completed(pending.poll(), 2, 8);
    check(pending.poll().empty() && pending.empty(), "external operation delivered twice");

    std::vector<std::uint64_t> seen;
    const auto second = std::make_shared<ExternalSignal>();
    auto first_wait = with_source(ExternalWait{std::make_shared<ExternalSignal>()});
    const auto first = std::get<ExternalWait>(first_wait.wait_source).signal;
    first_wait.attempt = [&](bool) {
        seen.push_back(10);
        second->signal();
        return value(10);
    };
    auto second_wait = with_source(ExternalWait{second});
    second_wait.attempt = [&](bool) {
        seen.push_back(20);
        return value(20);
    };
    pending.add(20, std::move(second_wait), false);
    pending.add(10, std::move(first_wait), false);
    first->signal();
    completed(pending.poll(), 10, 10);
    completed(pending.poll(), 20, 20);
    check(seen == std::vector<std::uint64_t>{10, 20}, "external wake during delivery affected the same snapshot");
}

void external_cancel_and_deadline() {
    Clock clock;
    PendingRequests pending(clock);
    for (const bool ready_before_cancel : {true, false}) {
        const auto signal = std::make_shared<ExternalSignal>();
        auto operation = with_source(ExternalWait{signal});
        int attempts = 0;
        operation.attempt = [&](bool cancelled) -> std::optional<HostCompletion> {
            ++attempts;
            check(cancelled != ready_before_cancel, "wrong attempt won the external cancellation race");
            if (cancelled) return std::nullopt;
            return value(2);
        };
        pending.add(9, std::move(operation), true);
        if (ready_before_cancel) signal->signal();
        pending.cancel(9);
        signal->signal();
        pending.cancel(9);
        auto done = pending.poll();
        if (ready_before_cancel) {
            completed(done, 9, 2, true);
        } else {
            check(done.size() == 1 && done[0].cancelled && !done[0].completion.success &&
                  done[0].completion.value.bits == host_error::cancelled, "external cancellation did not settle");
        }
        check(attempts == 1 && pending.poll().empty(), "late signal or duplicate cancel retried an answered operation");
    }

    auto operation = with_source(ExternalWait{std::make_shared<ExternalSignal>()});
    operation.deadline = 25;
    operation.attempt = [&](bool cancelled) -> std::optional<HostCompletion> {
        check(!cancelled && clock.time == 25, "unsignaled external operation ran before its deadline");
        return std::nullopt;
    };
    operation.expire = [] { return value(25); };
    pending.add(4, std::move(operation), false);
    check(pending.poll().empty() && clock.time == 0, "embedding poll waited for its deadline");
    clock.time = 25;
    completed(pending.poll(), 4, 25);
}

// PendingOperation::wake_at: a provider timer makes the driver attempt
// again without readiness, never expires the operation, and never moves a
// virtual clock.
void provider_wake_ups() {
    Clock clock;
    clock.time = 1'000;
    PendingRequests pending(clock);
    const auto signal = std::make_shared<ExternalSignal>();
    auto timed = with_source(ExternalWait{signal});
    int attempts = 0;
    std::int64_t wake = PendingOperation::no_deadline;
    timed.wake_at = [&](std::int64_t) { return wake; };
    timed.attempt = [&](bool) -> std::optional<HostCompletion> {
        if (++attempts == 2) return value(30);
        return std::nullopt;
    };
    pending.add(30, std::move(timed), false);
    check(pending.poll().empty() && attempts == 0, "an unset wake-up attempted the operation");
    wake = 2'000;
    check(pending.poll().empty() && attempts == 0, "a future wake-up attempted the operation");
    wake = 1'000;
    check(pending.poll().empty() && attempts == 1, "a due wake-up did not attempt the operation");
    completed(pending.wait(std::nullopt), 30, 30);
    check(clock.time == 1'000, "a wake-up moved the virtual clock");

    // A wake-up that keeps moving never expires the operation; the deadline does.
    auto bounded = with_source(ExternalWait{std::make_shared<ExternalSignal>()});
    int woken = 0;
    bool expired = false;
    bounded.deadline = 5'000;
    bounded.wake_at = [](std::int64_t now) { return now; };
    bounded.attempt = [&](bool) -> std::optional<HostCompletion> {
        ++woken;
        return std::nullopt;
    };
    bounded.expire = [&] {
        expired = true;
        return value(31);
    };
    pending.add(31, std::move(bounded), false);
    check(pending.poll().empty() && woken == 1 && !expired, "a wake-up expired the operation");
    completed(pending.wait(std::nullopt), 31, 31);
    check(expired && clock.time == 5'000, "the deadline did not expire a woken operation");
}

// BackgroundWork: run on every full check, never on a cancellation's own
// check, and its wake-up bounds the native wait without delivering anything.
void background_work() {
    struct Counting final : BackgroundWork {
        int runs = 0;
        std::int64_t wake = PendingOperation::no_deadline;
        bool live() const override { return true; }
        std::vector<PosixWait::Interest> interests() override { return {}; }
        std::int64_t wake_at(std::int64_t) override { return wake; }
        void run() override { ++runs; }
    } work;
    Clock clock;
    PendingRequests pending(clock);
    pending.add_background(&work);
    pending.add_background(&work);
    check(pending.poll().empty() && work.runs == 1, "background work did not run once per check");
    auto cancellable = with_source(ExternalWait{std::make_shared<ExternalSignal>()});
    cancellable.attempt = [](bool cancelled) -> std::optional<HostCompletion> {
        if (cancelled) return value(50);
        return std::nullopt;
    };
    pending.add(50, std::move(cancellable), true);
    pending.cancel(50);
    check(work.runs == 1, "a cancellation's own check ran background work");
    completed(pending.poll(), 50, 50, true);
    check(work.runs == 2, "background work missed a check");
}

// PendingRequests::service, between two slices of a run: it runs only live
// background work, at once when its wake-up has come and otherwise at most
// once per service_floor, and it never attempts or delivers an operation or
// moves the task clock.
void background_service() {
    struct Work final : BackgroundWork {
        bool is_live = false;
        bool due = false;
        int runs = 0;
        bool live() const override { return is_live; }
        std::vector<PosixWait::Interest> interests() override { return {}; }
        std::int64_t wake_at(std::int64_t now) override { return due ? now : PendingOperation::no_deadline; }
        void run() override { ++runs; }
    } work;
    Clock clock;
    clock.time = 7'000;
    PendingRequests pending(clock);
    check(!pending.background_live(), "no background work was reported live");
    pending.service();
    pending.add_background(&work);
    check(!pending.background_live(), "work that is not live was reported live");
    pending.service();
    check(work.runs == 0, "service() ran work that is not live");

    // The default wait source asks for an attempt on every check.
    int attempts = 0;
    PendingOperation operation;
    operation.attempt = [&](bool) -> std::optional<HostCompletion> {
        ++attempts;
        return value(80);
    };
    pending.add(80, std::move(operation), false);
    work.is_live = true;
    check(pending.background_live(), "live work was not reported live");
    // The first service() is past the floor and runs the work; one right
    // after it runs the work only once the floor has passed.
    const auto before = std::chrono::steady_clock::now();
    pending.service();
    pending.service();
    const auto elapsed = std::chrono::steady_clock::now() - before;
    check(work.runs >= 1, "service() did not run live work");
    if (elapsed < neura::nvm::service_floor) check(work.runs == 1, "service() ran work again within its floor");
    // Work whose wake-up has come runs on every call.
    work.due = true;
    const auto runs = work.runs;
    pending.service();
    pending.service();
    check(work.runs == runs + 2, "service() held back work whose wake-up has come");
    check(attempts == 0, "service() attempted a pending operation");
    check(clock.time == 7'000, "service() moved the task clock");
    check(pending.size() == 1, "service() delivered an operation");
    completed(pending.poll(), 80, 80, false);
    check(attempts == 1, "the check after service() attempted the operation once");
}

#ifdef _WIN32

class ManualEvent {
public:
    ManualEvent() : handle(::CreateEventW(nullptr, TRUE, FALSE, nullptr)) { check(handle != nullptr, "CreateEvent failed"); }
    ~ManualEvent() { ::CloseHandle(handle); }
    ManualEvent(const ManualEvent&) = delete;
    ManualEvent& operator=(const ManualEvent&) = delete;

    HANDLE handle;
};

void native_events() {
    LiveClock clock;
    PendingRequests pending(clock);
    std::array<ManualEvent, MAXIMUM_WAIT_OBJECTS + 2> events;
    const auto add = [&](std::size_t index, std::uint64_t sequence) {
        auto operation = with_source(WindowsWait{events[index].handle});
        operation.attempt = [sequence](bool) { return value(sequence); };
        pending.add(sequence, std::move(operation), false);
    };
    for (std::size_t index = 0; index < events.size(); ++index) add(index, index);
    add(0, events.size());
    check(pending.poll().empty(), "unsignaled Win32 wait ran");
    check(::SetEvent(events.back().handle) != 0 && ::SetEvent(events.front().handle) != 0, "SetEvent failed");
    const auto done = pending.poll();
    check(done.size() == 3 && done[0].sequence == 0 && done[1].sequence == events.size() - 1 &&
          done[2].sequence == events.size(), "Windows waits lost a shared handle or readiness beyond one wait set");
    check(pending.poll().empty(), "Win32 operation delivered twice");
}

std::vector<PendingRequests::Done> wait_for_some(PendingRequests& pending) {
    for (;;) {
        auto done = pending.wait(std::nullopt);
        if (!done.empty()) return done;
    }
}

// More handles than one WaitForMultipleObjects takes: a blocking wait still
// wakes for a handle beyond the first set, and a deadline still ends it.
void many_handles() {
    LiveClock clock;
    PendingRequests pending(clock);
    std::array<ManualEvent, MAXIMUM_WAIT_OBJECTS + 6> events;
    for (std::size_t index = 0; index < events.size(); ++index) {
        auto operation = with_source(WindowsWait{events[index].handle});
        operation.attempt = [index](bool) { return value(index); };
        pending.add(index, std::move(operation), false);
    }
    {
        std::jthread setter([&] {
            std::this_thread::sleep_for(5ms);
            ::SetEvent(events[MAXIMUM_WAIT_OBJECTS + 3].handle);
        });
        completed(wait_for_some(pending), MAXIMUM_WAIT_OBJECTS + 3, MAXIMUM_WAIT_OBJECTS + 3);
    }
    auto timeout = with_source(WindowsWait{events[MAXIMUM_WAIT_OBJECTS + 4].handle});
    const auto deadline = clock.now() + 3'000'000;
    timeout.deadline = deadline;
    timeout.attempt = [&](bool) -> std::optional<HostCompletion> {
        check(clock.now() >= deadline, "Win32 attempt ran before readiness or deadline");
        return std::nullopt;
    };
    timeout.expire = [] { return value(1000); };
    pending.add(1000, std::move(timeout), false);
    completed(wait_for_some(pending), 1000, 1000);
}

class Winsock {
public:
    Winsock() {
        WSADATA data{};
        check(::WSAStartup(MAKEWORD(2, 2), &data) == 0, "WSAStartup failed");
    }
    ~Winsock() { ::WSACleanup(); }
    Winsock(const Winsock&) = delete;
    Winsock& operator=(const Winsock&) = delete;
};

// A connected pair of loopback TCP sockets.
class SocketPair {
public:
    SocketPair() {
        const SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        check(listener != INVALID_SOCKET, "socket failed");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int length = sizeof address;
        const bool listening = ::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0 &&
                               ::listen(listener, 1) == 0 &&
                               ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0;
        writer_ = listening ? ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP) : INVALID_SOCKET;
        const bool connected =
            writer_ != INVALID_SOCKET && ::connect(writer_, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0;
        reader_ = connected ? ::accept(listener, nullptr, nullptr) : INVALID_SOCKET;
        ::closesocket(listener);
        if (reader_ == INVALID_SOCKET) {
            if (writer_ != INVALID_SOCKET) ::closesocket(writer_);
            throw std::runtime_error("loopback socket pair failed");
        }
    }
    ~SocketPair() {
        ::closesocket(reader_);
        ::closesocket(writer_);
    }
    SocketPair(const SocketPair&) = delete;
    SocketPair& operator=(const SocketPair&) = delete;

    std::intptr_t reader() const { return static_cast<std::intptr_t>(reader_); }
    std::intptr_t writer() const { return static_cast<std::intptr_t>(writer_); }
    void send(char byte) const { check(::send(writer_, &byte, 1, 0) == 1, "socket send failed"); }
    void await_readable() const {
        WSAPOLLFD entry{reader_, POLLRDNORM, 0};
        check(::WSAPoll(&entry, 1, 5000) == 1, "sent byte did not arrive");
    }
    void receive(char expected) const {
        char byte = 0;
        check(::recv(reader_, &byte, 1, 0) == 1 && byte == expected, "socket not readable or wrong byte");
    }

private:
    SOCKET reader_ = INVALID_SOCKET;
    SOCKET writer_ = INVALID_SOCKET;
};

// A PosixWait names a SOCKET on Windows and is waited for with WSAPoll, alone
// or together with handles.
void native_sockets() {
    const Winsock winsock;
    LiveClock clock;
    PendingRequests pending(clock);
    SocketPair first, second;
    const auto reader = [&](const SocketPair& pair, char byte) {
        auto operation = with_source(PosixWait{{pair.reader(), PosixWait::Events::Read}});
        operation.attempt = [&pair, byte](bool) { pair.receive(byte); return value(static_cast<unsigned char>(byte)); };
        return operation;
    };
    pending.add(20, reader(first, 'a'), false);
    pending.add(10, reader(second, 'b'), false);
    check(pending.poll().empty(), "unsignaled socket read ran");
    first.send('a');
    second.send('b');
    // Loopback delivery is not synchronous with send(): both bytes are there
    // before the check, which then finds both sockets ready together.
    first.await_readable();
    second.await_readable();
    const auto done = pending.poll();
    check(done.size() == 2 && done[0].sequence == 10 && done[0].completion.value.bits == 'b' &&
              done[1].sequence == 20 && done[1].completion.value.bits == 'a',
          "joint socket readiness was not delivered in order");

    // A writable socket is ready at once; the interest can switch sockets.
    bool reading = true;
    auto switching = with_source(PosixWait{{}, [&] {
        return reading ? PosixWait::Interest{first.reader(), PosixWait::Events::Read}
                       : PosixWait::Interest{second.writer(), PosixWait::Events::ReadWrite};
    }});
    switching.attempt = [&](bool) -> std::optional<HostCompletion> {
        if (!reading) return value(3);
        first.receive('c');
        reading = false;
        return std::nullopt;
    };
    pending.add(3, std::move(switching), false);
    first.send('c');
    const auto switched = wait_for_some(pending);
    check(!reading, "dynamic socket wait did not switch interest");
    completed(switched, 3, 3);

    auto timeout = with_source(PosixWait{{first.reader(), PosixWait::Events::Read}});
    const auto deadline = clock.now() + 3'000'000;
    timeout.deadline = deadline;
    timeout.attempt = [&](bool) -> std::optional<HostCompletion> {
        check(clock.now() >= deadline, "socket attempt ran before readiness or deadline");
        return std::nullopt;
    };
    timeout.expire = [] { return value(4); };
    pending.add(4, std::move(timeout), false);
    completed(wait_for_some(pending), 4, 4);

    {
        pending.add(5, reader(second, 'd'), false);
        std::jthread writer([&] {
            std::this_thread::sleep_for(5ms);
            second.send('d');
        });
        completed(wait_for_some(pending), 5, 'd');
    }

    // Sockets and handles in one wait: each wakes it, and neither is taken
    // for the other. Past one wait set of handles too.
    std::array<ManualEvent, MAXIMUM_WAIT_OBJECTS + 1> events;
    for (std::size_t index = 0; index < events.size(); ++index) {
        auto operation = with_source(WindowsWait{events[index].handle});
        operation.attempt = [index](bool) { return value(100 + index); };
        pending.add(100 + index, std::move(operation), false);
    }
    pending.add(6, reader(first, 'e'), false);
    {
        std::jthread setter([&] {
            std::this_thread::sleep_for(5ms);
            ::SetEvent(events.back().handle);
        });
        completed(wait_for_some(pending), 100 + events.size() - 1, 100 + events.size() - 1);
    }
    {
        std::jthread writer([&] {
            std::this_thread::sleep_for(5ms);
            first.send('e');
        });
        completed(wait_for_some(pending), 6, 'e');
    }
    check(pending.poll().empty(), "a socket or handle wait delivered twice");
}

// A socket that is not open is ready at once, as POLLNVAL makes it after
// poll(2): alone (WSAPoll fails the call), next to an open socket (WSAPoll
// neither counts it nor ends its wait) and next to a handle.
void closed_sockets() {
    const Winsock winsock;
    LiveClock clock;
    PendingRequests pending(clock);
    SocketPair open;
    // Created after the pair, so no socket of the test gets its value.
    const SOCKET doomed = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    check(doomed != INVALID_SOCKET, "socket failed");
    check(::closesocket(doomed) == 0, "closesocket failed");
    const auto closed = static_cast<std::intptr_t>(doomed);
    // A deadline instead of a wait without end if the closed socket is
    // missed; the attempt must come long before it.
    const auto closed_wait = [&](std::uint64_t sequence) {
        auto operation = with_source(PosixWait{{closed, PosixWait::Events::Read}});
        const auto added = clock.now();
        operation.deadline = added + 3'000'000'000;
        operation.attempt = [&clock, added, sequence](bool) {
            check(clock.now() - added < 1'000'000'000, "a closed socket was not ready at once");
            return value(sequence);
        };
        operation.expire = [] { return value(0); };
        return operation;
    };

    pending.add(1, closed_wait(1), false);
    completed(wait_for_some(pending), 1, 1);

    auto waiting = with_source(PosixWait{{open.reader(), PosixWait::Events::Read}});
    waiting.attempt = [&open](bool) { open.receive('x'); return value('x'); };
    pending.add(2, std::move(waiting), false);
    pending.add(3, closed_wait(3), false);
    completed(wait_for_some(pending), 3, 3);
    check(pending.poll().empty(), "an open socket was taken as ready next to a closed one");

    const ManualEvent event;
    auto handle = with_source(WindowsWait{event.handle});
    handle.attempt = [](bool) { return value(5); };
    pending.add(5, std::move(handle), false);
    pending.add(4, closed_wait(4), false);
    completed(wait_for_some(pending), 4, 4);
    check(pending.poll().empty(), "a handle or open socket was taken as ready next to a closed socket");

    open.send('x');
    open.await_readable();
    completed(wait_for_some(pending), 2, 'x');
    check(::SetEvent(event.handle) != 0, "SetEvent failed");
    completed(wait_for_some(pending), 5, 5);
}

#else

class Pipe {
public:
    Pipe() {
        check(::pipe(fds_) == 0, "pipe failed");
        if (::fcntl(fds_[0], F_SETFL, O_NONBLOCK) != 0) {
            ::close(fds_[0]);
            ::close(fds_[1]);
            throw std::runtime_error("fcntl failed");
        }
    }
    ~Pipe() { ::close(fds_[0]); ::close(fds_[1]); }
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;

    int reader() const { return fds_[0]; }
    int writer() const { return fds_[1]; }
    void send(char byte) const { check(::write(writer(), &byte, 1) == 1, "pipe write failed"); }
    void receive(char expected) const {
        char byte = 0;
        check(::read(reader(), &byte, 1) == 1 && byte == expected, "pipe not readable or wrong byte");
    }

private:
    int fds_[2];
};

// A dup keeps the old open file description (and its epoll interest) alive
// even after the provider replaces the descriptor under the same number.
void replaced_descriptor() {
    LiveClock clock;
    PendingRequests pending(clock);
    Pipe original, replacement;
    const int fd = original.reader();
    auto op = with_source(PosixWait{{}, [fd] { return PosixWait::Interest{fd, PosixWait::Events::Read}; }});
    op.attempt = [](bool) { return value(15); };
    pending.add(15, std::move(op), false);
    check(pending.poll().empty(), "idle operation ran");
    const int alias = ::dup(fd);
    check(alias >= 0, "dup failed");
    check(::dup2(replacement.reader(), fd) == fd, "dup2 failed");
    original.send('a');
    const auto stale = pending.poll();
    ::close(alias);
    check(stale.empty(), "stale readiness reached a replacement descriptor");
    replacement.send('b');
    completed(pending.poll(), 15, 15);
}

// A stable descriptor can change position in the ready array when another
// operation completes. Keep readiness level-triggered over short reads, and
// don't hold a provider alive after cancellation.
void leased_descriptors() {
    LiveClock clock;
    PendingRequests pending(clock);
    const auto add = [&](int sequence, const std::shared_ptr<Pipe>& pipe, int bytes) {
        auto op = with_source(PosixWait{{pipe->reader(), PosixWait::Events::Read}, {}, pipe});
        op.attempt = [pipe, bytes, sequence](bool cancel) mutable -> std::optional<HostCompletion> {
            if (cancel) return value(0);
            pipe->receive('x');
            if (--bytes > 0) return std::nullopt;
            return value(sequence);
        };
        pending.add(sequence, std::move(op), true);
    };
    auto first = std::make_shared<Pipe>();
    auto second = std::make_shared<Pipe>();
    add(1, first, 1);
    add(2, second, 2);
    check(pending.poll().empty(), "idle leased descriptors fired");
    first->send('x');
    completed(pending.poll(), 1, 1);
    second->send('x');
    second->send('x');
    check(pending.poll().empty(), "partial read finished early");
    completed(pending.poll(), 2, 2);
    std::weak_ptr<Pipe> lease = second;
    add(3, second, 1);
    second.reset();
    check(pending.poll().empty(), "readiness survived draining");
    pending.cancel(3);
    completed(pending.poll(), 3, 0, true);
    check(lease.expired(), "cancelled operation retained its descriptor");
}

#ifdef __linux__
// Actual driver queue, level-triggered owned descriptors and a deterministic
// task clock; both backends must present the very same readiness cut.
void ordered_leased_waits() {
    for (const auto backend : {IoBackend::Poll, IoBackend::Epoll}) {
        Clock clock;
        PendingRequests pending(clock, backend);
        const auto insert = [&](std::uint64_t seq, const std::shared_ptr<Pipe>& pipe, std::int64_t deadline,
                                bool advance_clock, bool expire_first) {
            auto op = with_source(PosixWait{{pipe->reader(), PosixWait::Events::Read}, {}, pipe});
            op.deadline = deadline;
            op.expire_without_attempt = expire_first;
            op.expire = [] { return value(99); };
            op.attempt = [pipe, &clock, seq, advance_clock](bool cancel) -> std::optional<HostCompletion> {
                if (cancel) return value(98);
                char byte;
                if (::read(pipe->reader(), &byte, 1) != 1) return std::nullopt;
                if (advance_clock) clock.time = 40;
                return value(seq);
            };
            pending.add(seq, std::move(op), true);
        };
        auto first = std::make_shared<Pipe>();
        auto middle = std::make_shared<Pipe>();
        auto strict = std::make_shared<Pipe>();
        auto last = std::make_shared<Pipe>();
        const auto never = PendingOperation::no_deadline;
        insert(20, last, 20, false, false);
        insert(4, middle, 20, false, false);
        insert(5, strict, 20, false, true);
        insert(1, first, never, true, false);
        check(pending.poll().empty(), "idle ordered waits produced an answer");
        last->send('x');
        strict->send('x');
        first->send('x');
        const auto simultaneous = pending.poll();
        check(simultaneous.size() == 4, "clock/readiness cut lost an operation");
        const std::array<std::uint64_t, 4> sequences{1, 4, 5, 20};
        const std::array<std::uint64_t, 4> answers{1, 99, 99, 20};
        for (std::size_t i = 0; i < answers.size(); ++i)
            check(simultaneous[i].sequence == sequences[i] && simultaneous[i].completion.value.bits == answers[i] &&
                  !simultaneous[i].cancelled, "wrong readiness/expiry order or tie precedence");
        strict->receive('x'); // expire_without_attempt cannot consume a byte.

        clock.time = 0;
        insert(8, middle, 25, false, false);
        insert(9, first, 20, false, false);
        check(pending.wait(15).empty() && clock.time == 15, "scheduler timer did not win");
        completed(pending.wait(std::nullopt), 9, 99);
        check(clock.time == 20, "operation timer did not win");
        middle->send('x');
        pending.cancel(8); // final readiness gets first refusal before cancel
        completed(pending.poll(), 8, 8, true);
        check(pending.empty(), "cancellation retained an answer");
    }
}

void leased_wait_falls_back_as_a_complete_cut() {
    Clock clock;
    PendingRequests pending(clock, IoBackend::Epoll);
    auto pipe = std::make_shared<Pipe>();
    auto leased = with_source(PosixWait{{pipe->reader(), PosixWait::Events::Read}, {}, pipe});
    leased.attempt = [pipe](bool) { pipe->receive('x'); return value(8); };
    pending.add(8, std::move(leased), false);
    check(pending.poll().empty(), "idle leased source completed");
    auto file = std::shared_ptr<std::FILE>(std::tmpfile(), [](std::FILE* handle) {
        if (handle) std::fclose(handle);
    });
    check(file != nullptr, "temporary file unavailable");
    auto regular = with_source(PosixWait{{::fileno(file.get()), PosixWait::Events::Read}, {}, file});
    regular.attempt = [file](bool) { return value(2); };
    pending.add(2, std::move(regular), false); // Linux refuses epoll registration of a regular file.
    pipe->send('x');
    auto cut = pending.poll();
    check(cut.size() == 2 && cut[0].sequence == 2 && cut[1].sequence == 8 && pending.empty(),
          "kernel refusal delivered a partial or reordered snapshot");

    // When a later callback raises, an already settled earlier one is not
    // attempted again on the next check even though the watcher was live.
    unsigned early_calls = 0;
    auto early = with_source(PosixWait{{pipe->reader(), PosixWait::Events::Read}, {}, pipe});
    early.attempt = [pipe, &early_calls](bool) { ++early_calls; pipe->receive('x'); return value(1); };
    auto fault = std::make_shared<Pipe>();
    auto late = with_source(PosixWait{{fault->reader(), PosixWait::Events::Read}, {}, fault});
    late.attempt = [fault](bool cancelled) -> HostCompletion {
        if (cancelled) return value(4);
        fault->receive('x');
        throw std::logic_error("intentional provider fault");
    };
    pending.add(1, std::move(early), false);
    pending.add(4, std::move(late), true);
    check(pending.poll().empty(), "idle recovery fixture completed");
    pipe->send('x');
    fault->send('x');
    try {
        (void)pending.poll();
        check(false, "provider fault swallowed");
    } catch (const std::logic_error& failure) {
        check(std::string_view(failure.what()) == "intentional provider fault", "wrong provider fault");
    }
    pending.cancel(4);
    auto recovered = pending.poll();
    check(early_calls == 1 && recovered.size() == 2 && recovered[0].sequence == 1 &&
          recovered[1].sequence == 4 && recovered[1].cancelled, "completed callback repeated after a fault");
}

// The persistent set holds a request whose descriptor stays the same until it
// ends. A leased request whose descriptor changes, that asks for a wake-up or
// that has phases takes the full check, and does not go on waiting for the
// descriptor it began with. So does one whose descriptor nobody leases.
void leased_requests_that_change_take_the_full_check() {
    for (const auto backend : {IoBackend::Poll, IoBackend::Epoll}) {
        const auto old = std::make_shared<Pipe>();
        const auto next = std::make_shared<Pipe>();
        const auto read_from = [](const std::shared_ptr<Pipe>& pipe) {
            return PosixWait{{pipe->reader(), PosixWait::Events::Read}, {}, pipe};
        };

        Clock clock;
        PendingRequests changing(clock, backend);
        auto source = read_from(old);
        auto* now = &old;
        source.current_interest = [&] { return PosixWait::Interest{(*now)->reader(), PosixWait::Events::Read}; };
        auto operation = with_source(std::move(source));
        operation.attempt = [](bool) { return value(1); };
        changing.add(1, std::move(operation), false);
        check(changing.poll().empty(), "a request without data ended");
        now = &next;
        next->send('x');
        completed(changing.poll(), 1, 1);

        PendingRequests waking(clock, backend);
        operation = with_source(read_from(old));
        operation.attempt = [](bool) { return value(2); };
        operation.wake_at = [&](std::int64_t) { return std::int64_t{50}; };
        waking.add(2, std::move(operation), false);
        clock.time = 49;
        check(waking.poll().empty(), "a request woke up early");
        clock.time = 50;
        completed(waking.poll(), 2, 2);

        PendingRequests phased(clock, backend);
        int attempts = 0;
        operation = with_source(read_from(old));
        operation.attempt_phase = [&](WaitSource& wait, bool, bool) -> std::optional<HostCompletion> {
            if (++attempts == 2) return value(3);
            old->receive('y');
            wait = read_from(next);
            return std::nullopt;
        };
        phased.add(3, std::move(operation), false);
        old->send('y');
        // `next` still has its byte: the second phase is ready at once.
        check(phased.poll().empty() && attempts == 1, "the first phase ended the request");
        completed(phased.poll(), 3, 3);

        // Nothing keeps this descriptor open. A check that asks for it again
        // finds it closed; a set would drop it and never report it.
        const int unowned = ::dup(old->reader());
        check(unowned >= 0, "dup failed");
        PendingRequests closing(clock, backend);
        operation = with_source(PosixWait{{unowned, PosixWait::Events::Read}});
        operation.attempt = [](bool) { return value(4); };
        closing.add(4, std::move(operation), false);
        check(closing.poll().empty(), "a request without data ended");
        ::close(unowned);
        completed(closing.poll(), 4, 4);
    }
}

void leased_descriptor_reuse() {
    const auto old = std::make_shared<Pipe>();
    const auto replacement = std::make_shared<Pipe>();
    Clock clock;
    PendingRequests pending(clock, IoBackend::Epoll);
    const auto adopt = [](int fd) {
        check(fd >= 0, "dup failed");
        return std::shared_ptr<int>(new int(fd), [](int* owned) { ::close(*owned); delete owned; });
    };
    const auto add = [&](const std::shared_ptr<int>& owner) {
        auto op = with_source(PosixWait{{*owner, PosixWait::Events::Read}, {}, owner});
        op.attempt = [owner](bool cancel) -> std::optional<HostCompletion> {
            if (cancel) return value(99);
            char byte = 0;
            return ::read(*owner, &byte, 1) == 1 ? std::optional(value(byte)) : std::nullopt;
        };
        pending.add(17, std::move(op), true);
    };
    auto a = adopt(::dup(old->reader()));
    const auto recycled = *a;
    std::weak_ptr<int> retired = a;
    add(a);
    a.reset();
    check(pending.poll().empty(), "old descriptor started ready");
    pending.cancel(17);
    completed(pending.poll(), 17, 99, true);
    check(retired.expired(), "epoll kept the retired registration owner");
    auto b = adopt(::dup2(replacement->reader(), recycled));
    check(*b == recycled, "descriptor number did not recycle");
    add(b);
    old->send('o'); // The original open file description still exists.
    check(pending.poll().empty(), "old file or operation token resumed the new owner");
    replacement->send('n');
    completed(pending.poll(), 17, 'n');
}
#endif

void phase_change() {
    const auto operation = [](const std::shared_ptr<ExternalSignal>& signal,
                              const std::shared_ptr<Pipe>& pipe, unsigned& attempts) {
        auto op = with_source(ExternalWait{signal});
        op.expire = [] { return value(77); };
        op.attempt_phase = [pipe, &attempts](WaitSource& source, bool cancelled, bool) -> std::optional<HostCompletion> {
            ++attempts;
            const bool external = std::holds_alternative<ExternalWait>(source);
            if (cancelled) return value(external ? 11 : 12);
            if (external) {
                source = PosixWait{{pipe->reader(), PosixWait::Events::Read}, {}, pipe};
                return std::nullopt;
            }
            pipe->receive('p');
            return value(42);
        };
        return op;
    };
    for (int scenario = 0; scenario < 5; ++scenario) {
        Clock clock;
        PendingRequests pending(clock);
        auto signal = std::make_shared<ExternalSignal>();
        auto pipe = std::make_shared<Pipe>();
        unsigned attempts = 0;
        auto op = operation(signal, pipe, attempts);
        if (scenario >= 3) {
            op.deadline = 10;
            op.expire_without_attempt = true;
        }
        constexpr std::uint64_t sequence = 8;
        pending.add(sequence, std::move(op), true);
        check(pending.poll().empty() && attempts == 0, "unsignaled phase ran");
        if (scenario == 1) {
            pending.cancel(sequence);
            completed(pending.poll(), sequence, 11, true);
        } else if (scenario == 3) {
            completed(pending.wait(std::nullopt), sequence, 77);
            check(clock.time == 10 && attempts == 0, "virtual deadline should expire external phase");
        } else {
            signal->signal();
            check(pending.poll().empty() && attempts == 1 && pending.size() == 1,
                  "phase transition allocated another request or finished the old one");
            signal->signal(); // Late producer completion for the previous phase.
            check(pending.poll().empty() && attempts == 1, "stale signal reached native phase");
            if (scenario == 2) {
                pending.cancel(sequence);
                completed(pending.poll(), sequence, 12, true);
            } else if (scenario == 4) {
                completed(pending.wait(std::nullopt), sequence, 77);
                check(clock.time == 10 && attempts == 1, "virtual deadline should expire native phase");
            } else {
                pipe->send('p');
                // Cancel first checks for a ready completion, including when
                // readiness now belongs to the transitioned native source.
                pending.cancel(sequence);
                completed(pending.poll(), sequence, 42, true);
            }
        }
        signal->signal();
        pending.cancel(sequence);
        check(pending.empty() && pending.poll().empty(), "stale signal yielded a second outcome");
    }
}

void phase_fairness() {
    const auto signal = std::make_shared<ExternalSignal>();
    // Publish on the clock read that computes the native wait timeout.
    // Neither operation has a deadline or provider timer, so the driver's
    // initial nonblocking readiness check does not read this clock.
    class PublishAtWait final : public TaskClock {
    public:
        explicit PublishAtWait(ExternalSignal& signal) : signal_(signal) {}
        std::int64_t now() override {
            check(!published, "mixed wait read the clock twice");
            published = true;
            signal_.signal();
            return 0;
        }
        void wait_until(std::int64_t) override {
            throw std::logic_error("mixed native wait did not use the native backend");
        }
        bool published = false;
    private:
        ExternalSignal& signal_;
    } clock(*signal);
    PendingRequests pending(clock);
    Pipe still_idle, transitioned;
    unsigned entered_native = 0;
    auto phase = with_source(ExternalWait{signal});
    phase.attempt_phase = [&](WaitSource& source, bool, bool) -> std::optional<HostCompletion> {
        if (std::holds_alternative<ExternalWait>(source)) {
            check(clock.published, "initial probe ran an unsignaled operation");
            ++entered_native;
            source = PosixWait{{transitioned.reader(), PosixWait::Events::Read}};
            return std::nullopt;
        }
        transitioned.receive('q');
        return value(42);
    };
    pending.add(1, std::move(phase), false);
    auto idle = with_source(PosixWait{{still_idle.reader(), PosixWait::Events::Read}});
    idle.attempt = [](bool) -> std::optional<HostCompletion> { throw std::logic_error("idle native wait ran"); };
    pending.add(2, std::move(idle), false);
    // The quiet native descriptor cannot wake this call. Without the
    // external retry bound the backend would instead wait for the far
    // caller deadline, beyond the CTest watchdog. Do not compare a real
    // clock to an arbitrary threshold on a contended machine.
    constexpr std::int64_t far_deadline = 60'000'000'000;
    check(pending.wait(far_deadline).empty() && clock.published && entered_native == 1 &&
          pending.size() == 2, "native wait starved the signaled external phase");
    transitioned.send('q');
    completed(pending.poll(), 1, 42);
}

void native_events() {
    LiveClock clock;
    PendingRequests pending(clock);
    Pipe first, second;
    const auto reader = [&](const Pipe& pipe, char byte) {
        auto operation = with_source(PosixWait{{pipe.reader(), PosixWait::Events::Read}});
        operation.attempt = [&pipe, byte](bool) { pipe.receive(byte); return value(static_cast<unsigned char>(byte)); };
        return operation;
    };
    pending.add(20, reader(first, 'a'), false);
    pending.add(10, reader(second, 'b'), false);
    check(pending.poll().empty(), "unsignaled POSIX read ran");
    first.send('a');
    second.send('b');
    const auto done = pending.poll();
    check(done.size() == 2 && done[0].sequence == 10 && done[0].completion.value.bits == 'b' &&
          done[1].sequence == 20 && done[1].completion.value.bits == 'a', "joint readiness was not delivered in order");

    bool reading = true;
    auto switching = with_source(PosixWait{{}, [&] {
        return reading ? PosixWait::Interest{first.reader(), PosixWait::Events::Read}
                       : PosixWait::Interest{second.writer(), PosixWait::Events::ReadWrite};
    }});
    switching.attempt = [&](bool) -> std::optional<HostCompletion> {
        if (!reading) return value(3);
        first.receive('c');
        reading = false;
        return std::nullopt;
    };
    pending.add(3, std::move(switching), false);
    first.send('c');
    check(pending.poll().empty() && !reading, "dynamic wait did not switch interest");
    completed(pending.poll(), 3, 3);

    auto timeout = with_source(PosixWait{{first.reader(), PosixWait::Events::Read}});
    const auto deadline = clock.now() + 3'000'000;
    timeout.deadline = deadline;
    timeout.attempt = [&](bool) -> std::optional<HostCompletion> {
        check(clock.now() >= deadline, "POSIX attempt ran before readiness or deadline");
        return std::nullopt;
    };
    timeout.expire = [] { return value(4); };
    pending.add(4, std::move(timeout), false);
    while (!pending.empty()) {
        auto expired = pending.wait(std::nullopt);
        if (!expired.empty()) completed(expired, 4, 4);
    }

    auto ready = reader(second, 'd');
    pending.add(5, std::move(ready), false);
    std::jthread writer([&] {
        std::this_thread::sleep_for(5ms);
        second.send('d');
    });
    while (!pending.empty()) {
        auto awakened = pending.wait(std::nullopt);
        if (!awakened.empty()) completed(awakened, 5, 'd');
    }
}

// One descriptor named by two pending operations and by background work in
// the same wait (a QUIC connection's socket): every backend wakes all of them.
void shared_descriptor() {
    LiveClock clock;
    PendingRequests pending(clock);
    Pipe shared;
    struct Watching final : BackgroundWork {
        int descriptor = -1;
        int runs = 0;
        bool live() const override { return true; }
        std::vector<PosixWait::Interest> interests() override {
            return {PosixWait::Interest{descriptor, PosixWait::Events::Read}};
        }
        std::int64_t wake_at(std::int64_t) override { return PendingOperation::no_deadline; }
        void run() override { ++runs; }
    } work;
    work.descriptor = shared.reader();
    pending.add_background(&work);
    bool readable = false;
    for (const std::uint64_t sequence : {70, 71}) {
        auto operation = with_source(PosixWait{{shared.reader(), PosixWait::Events::Read}});
        operation.attempt = [&, sequence](bool) -> std::optional<HostCompletion> {
            if (!readable) return std::nullopt;
            return value(sequence);
        };
        pending.add(sequence, std::move(operation), false);
    }
    check(pending.poll().empty(), "operations on an idle shared descriptor completed");
    readable = true;
    shared.send('s');
    std::vector<PendingRequests::Done> done;
    while (done.size() < 2) {
        for (auto& answer : pending.wait(std::nullopt)) done.push_back(answer);
    }
    check(done.size() == 2 && done[0].sequence == 70 && done[1].sequence == 71 && work.runs >= 2,
          "a shared descriptor did not wake both operations and the background work");
}

// A queue keeps the storage of a check for its next one. Two runs that take
// turns on one thread, as on an event loop, share none of it, and a check sees
// only its own descriptors, whatever the queue's earlier checks held.
void checks_do_not_see_each_other() {
    std::array<Pipe, 4> pipes;
    std::array<int, 4> attempts{};
    const auto reader = [&](std::size_t index) {
        // An interest that is asked for at each check takes the full check.
        PosixWait source{PosixWait::Interest{pipes[index].reader(), PosixWait::Events::Read}};
        source.current_interest = [fd = pipes[index].reader()] {
            return PosixWait::Interest{fd, PosixWait::Events::Read};
        };
        auto operation = with_source(std::move(source));
        operation.attempt = [&attempts, index](bool) -> std::optional<HostCompletion> {
            ++attempts[index];
            return value(index);
        };
        return operation;
    };
    Clock clock;
    PendingRequests first(clock), second(clock);
    first.add(1, reader(0), false);
    first.add(2, reader(1), false);
    first.add(3, reader(2), false);
    second.add(1, reader(3), false);
    check(first.poll().empty() && second.poll().empty(), "a request without data ended");
    // The first queue's only ready descriptor is the last of three; the second
    // queue has one, in the place of the first queue's first.
    pipes[2].send('x');
    check(second.poll().empty() && attempts[3] == 0, "a queue saw the readiness of another");
    completed(first.poll(), 3, 2);
    check(second.poll().empty() && first.poll().empty(), "readiness outlived its check");
    pipes[3].send('x');
    check(first.poll().empty(), "a queue saw the readiness of another");
    completed(second.poll(), 1, 3);
    check((attempts == std::array<int, 4>{0, 0, 1, 1}), "a request was attempted without readiness");

    // The third pipe still has its byte and nobody waits for it: a check that
    // still looked at it would end the wait at once.
    LiveClock live;
    PendingRequests waiting(live);
    waiting.add(1, reader(2), false);
    completed(waiting.poll(), 1, 2);
    waiting.add(2, reader(0), false);
    const auto until = live.now() + 20'000'000;
    check(waiting.wait(until).empty() && live.now() >= until - 10'000'000,
          "a descriptor of an earlier check ended a wait");

    // A check that ends in an exception leaves nothing for the next one.
    PosixWait broken{PosixWait::Interest{pipes[2].reader(), PosixWait::Events::Read}};
    bool failing = true;
    broken.current_interest = [&, fd = pipes[2].reader()] {
        if (failing) throw std::runtime_error("no interest");
        return PosixWait::Interest{fd, PosixWait::Events::Read};
    };
    auto operation = with_source(std::move(broken));
    operation.attempt = [](bool) -> std::optional<HostCompletion> { return value(9); };
    first.add(4, std::move(operation), false);
    bool thrown = false;
    try {
        static_cast<void>(first.poll());
    } catch (const std::runtime_error&) {
        thrown = true;
    }
    check(thrown, "the failing interest was not asked");
    failing = false;
    pipes[0].send('x');
    const auto done = first.poll();
    check(done.size() == 2 && done[0].sequence == 1 && done[1].sequence == 4 && attempts[0] == 1,
          "the check after a failed one is wrong");
}

// The no-spin guard: a wake-up that always answers "now" while its attempts
// never finish is backed off, so the driver does not busy-wait.
void wake_up_guard() {
    LiveClock clock;
    PendingRequests pending(clock);
    Pipe quiet;
    auto stuck = with_source(PosixWait{{quiet.reader(), PosixWait::Events::Read}});
    int attempts = 0;
    stuck.wake_at = [](std::int64_t now) { return now; };
    stuck.attempt = [&](bool cancelled) -> std::optional<HostCompletion> {
        ++attempts;
        if (cancelled) return value(60);
        return std::nullopt;
    };
    pending.add(60, std::move(stuck), true);
    const auto end = clock.now() + 300'000'000;
    int returns = 0;
    while (clock.now() < end) {
        static_cast<void>(pending.wait(end));
        ++returns;
    }
    check(attempts < 40 && returns < 40, "a wake-up that never finishes made the driver spin");
    pending.cancel(60);
    completed(pending.poll(), 60, 60, true);
}

// A live clock: the driver sleeps until the wake-up, not until readiness,
// and does not spin while it waits.
void live_wake_up() {
    LiveClock clock;
    PendingRequests pending(clock);
    Pipe quiet;
    auto timer = with_source(PosixWait{{quiet.reader(), PosixWait::Events::Read}});
    const auto due = clock.now() + 20'000'000;
    int attempts = 0;
    timer.wake_at = [due](std::int64_t) { return due; };
    timer.attempt = [&](bool) -> std::optional<HostCompletion> {
        ++attempts;
        if (clock.now() >= due) return value(40);
        return std::nullopt;
    };
    pending.add(40, std::move(timer), false);
    std::vector<PendingRequests::Done> done;
    while (done.empty()) done = pending.wait(std::nullopt);
    completed(done, 40, 40);
    check(clock.now() >= due, "the wake-up was attempted early");
    check(attempts <= 3, "the driver spun before the wake-up");
}

#endif

} // namespace

int main() {
    try {
        // NEURA_IO_BACKEND selects the backend these waits use; a requested
        // backend this kernel has must be the one in use, or the run would
        // test poll(2) twice.
        const auto backend = neura::nvm::io_backend();
        std::cout << "driver backend: " << neura::nvm::io_backend_name(backend) << '\n';
#ifdef _WIN32
        // Windows ignores NEURA_IO_BACKEND (W14).
        polled_and_external();
        external_cancel_and_deadline();
        native_events();
        many_handles();
        native_sockets();
        closed_sockets();
        provider_wake_ups();
        background_work();
        background_service();
#else
#ifdef __linux__
        const auto* setting = std::getenv("NEURA_IO_BACKEND");
        const std::string_view name = setting ? setting : "";
        const auto expected = name.empty() || name == "epoll" ? IoBackend::Epoll
                              : name == "io_uring" ? IoBackend::IoUring : IoBackend::Poll;
        check(backend == expected, "wrong Linux wait backend");
        if (backend == IoBackend::IoUring) {
            // Without io_uring the documented behaviour is the fallback to
            // poll(2) (docs/runtime/NVM.md), so the same waits must still hold.
            io_uring_params parameters{};
            const auto descriptor = ::syscall(__NR_io_uring_setup, 2, &parameters);
            if (descriptor < 0) {
                std::cout << "io_uring: fallback path, because io_uring_setup failed on this host ("
                          << std::strerror(errno) << "); checking the waits through poll(2)\n";
            } else {
                std::cout << "io_uring: strict path, because io_uring_setup succeeded\n";
                ::close(static_cast<int>(descriptor));
            }
        }
#endif
        due_time_keeps_the_event_loop();
        polled_and_external();
        external_cancel_and_deadline();
        replaced_descriptor();
        leased_descriptors();
#ifdef __linux__
        ordered_leased_waits();
        leased_requests_that_change_take_the_full_check();
        leased_descriptor_reuse();
        leased_wait_falls_back_as_a_complete_cut();
#endif
        phase_change();
        phase_fairness();
        native_events();
        provider_wake_ups();
        background_work();
        background_service();
        live_wake_up();
        wake_up_guard();
        checks_do_not_see_each_other();
        shared_descriptor();
#endif
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
