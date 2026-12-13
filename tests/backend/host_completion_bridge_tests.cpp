#include "nvm/host_completion_bridge.hpp"

#include <array>
#include <chrono>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <stdexcept>
#include <sys/epoll.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace neura::nvm;
using Bridge = HostCompletionBridge;
using Publish = ReactorWakeup::Publish;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Clock final : TaskClock {
    std::int64_t now() override { return time; }
    void wait_until(std::int64_t) override { throw std::logic_error("reactor blocked its task clock"); }
    std::int64_t time = 0;
};

HostCompletion value(std::uint64_t bits) { return HostCompletion::ok(HostValue{bits, {}}); }

PendingOperation operation(const Bridge::Publisher& sender, std::uint64_t bits, int& attempts) {
    PendingOperation op;
    op.wait_source = sender.wait_source();
    op.attempt = [&, bits](bool cancel) -> std::optional<HostCompletion> {
        ++attempts;
        return value(cancel ? 99 : bits);
    };
    return op;
}

class Fd {
public:
    explicit Fd(int descriptor) : fd(descriptor) { check(fd >= 0, "fd creation failed"); }
    ~Fd() { ::close(fd); }
    Fd(const Fd&) = delete;
    int fd;
};

bool readable(int fd, int timeout = 0) {
    pollfd event{fd, POLLIN, 0};
    const int status = ::poll(&event, 1, timeout);
    check(status >= 0 && !(event.revents & (POLLERR | POLLNVAL | POLLHUP)), "invalid poll result");
    return (event.revents & POLLIN) != 0;
}

void out_of_order_and_native() {
    Bridge bridge(4), unrelated(1);
    const auto a = *bridge.open_execution(), b = *bridge.open_execution();
    const auto other = *unrelated.open_execution();
    auto left = *bridge.subscribe(a, 17), right = *bridge.subscribe(b, 17);
    check(!bridge.subscribe(a, 17) && !bridge.subscribe(other, 17), "aliased execution or sequence");
    Clock first_clock, second_clock;
    PendingRequests first(first_clock), second(second_clock);
    int a_attempt = 0, b_attempt = 0, native_attempt = 0;
    first.add(17, operation(left, 1, a_attempt), true);
    second.add(17, operation(right, 2, b_attempt), true);
    // Add a separately watched native descriptor in the first execution.
    int fds[2];
    check(::pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0, "pipe failed");
    const Fd rd(fds[0]), wr(fds[1]), reactor(::epoll_create1(EPOLL_CLOEXEC));
    PendingOperation native;
    native.wait_source = PosixWait{{rd.fd, PosixWait::Events::Read}};
    native.attempt = [&](bool) -> std::optional<HostCompletion> {
        char byte;
        check(::read(rd.fd, &byte, 1) == 1, "false native wake");
        ++native_attempt;
        return value(3);
    };
    first.add(18, std::move(native), true);
    const auto watch = bridge.watch();
    epoll_event notify{}, native_io{};
    notify.events = native_io.events = EPOLLIN;
    notify.data.u64 = 17;
    native_io.data.u64 = 18;
    check(::epoll_ctl(reactor.fd, EPOLL_CTL_ADD, watch.descriptor(), &notify) == 0 &&
          ::epoll_ctl(reactor.fd, EPOLL_CTL_ADD, rd.fd, &native_io) == 0, "epoll registration failed");

    // Deliberately submit the same operation sequence in reverse execution order.
    std::jthread driver_work([&] {
        static_cast<void>(right.notify());
        static_cast<void>(left.notify());
    });
    driver_work.join();
    check(::write(wr.fd, "n", 1) == 1, "signal native readiness");
    std::array<Bridge::Route, 1> one;
    std::vector<std::uint64_t> completions;
    bool saw_native_readiness = false;
    for (int i = 0; i < 4 && (!saw_native_readiness || completions.size() < 2); ++i) {
        epoll_event evt{};
        check(::epoll_wait(reactor.fd, &evt, 1, 500) == 1, "reactor did not see ready work");
        if (evt.data.u64 == 18) {
            saw_native_readiness = true;
            // Keep the pipe readable until the external handoffs have both
            // run, so forced small wake batches contend with native I/O.
            continue;
        }
        check(bridge.drain(one).count == 1, "wrong wake batch size");
        const auto& route = one[0];
        const bool is_left = route.execution() == a;
        check(route.sequence() == 17 && !bridge.poll(route, is_left ? b : a, is_left ? second : first),
              "matched stale execution");
        // Even if the embedder guesses the wrong PendingRequests object,
        // exact signal identity fences the matching sequence.
        check(!bridge.poll(route, route.execution(), is_left ? second : first), "probed mistaken pending queue");
        auto answer = bridge.poll(route, route.execution(), is_left ? first : second);
        check(answer && answer->sequence == 17 && !answer->cancelled, "external route did not complete");
        completions.push_back(answer->completion.value.bits);
        check(bridge.retire(route.execution(), route.sequence()), "completion not retired");
    }
    check(saw_native_readiness && native_attempt == 0 && a_attempt == 1 && b_attempt == 1 &&
          completions == std::vector<std::uint64_t>{2, 1}, "same-id routing or native fairness broke");
    const auto finish = first.poll();
    check(finish.size() == 1 && finish[0].sequence == 18 && native_attempt == 1,
          "ordinary driver failed after targeted checks");
}

void cancel_expire_and_close() {
    Bridge bridge(1);
    auto watch = bridge.watch();
    auto run = *bridge.open_execution();
    check(!bridge.open_execution(), "execution cap exceeded");
    auto early = *bridge.subscribe(run, 9);
    Clock clock;
    PendingRequests pending(clock);
    int attempts = 0;
    pending.add(9, operation(early, 21, attempts), true);
    pending.cancel(9);
    check(early.notify() == Publish::Queued, "late producer could not queue before retirement");
    std::array<Bridge::Route, 1> batch;
    check(bridge.drain(batch).count == 1, "cancelled event missing");
    auto done = bridge.poll(batch[0], run, pending);
    check(done && done->cancelled && done->completion.value.bits == 99 && attempts == 1, "cancelled result changed");
    check(bridge.retire(run, 9) && early.notify() == Publish::Retired, "cancelled producer not retired");

    auto later = *bridge.subscribe(run, 9);
    auto expires = operation(later, 31, attempts);
    expires.deadline = 10;
    expires.expire_without_attempt = true;
    expires.expire = [] { return value(88); };
    pending.add(9, std::move(expires), true);
    check(!bridge.poll(batch[0], run, pending) && !readable(watch.descriptor()),
          "old route affected reused sequence");
    clock.time = 10;
    // The reactor's clock manager must still act on a timer with no wake;
    // here a readiness notification races the deadline and loses.
    check(later.notify() == Publish::Queued && bridge.drain(batch).count == 1, "deadline notification missing");
    done = bridge.poll(batch[0], run, pending);
    check(done && done->completion.value.bits == 88 && attempts == 1, "expiry or ready ordering changed");
    check(bridge.close_execution(run) && later.notify() == Publish::Retired, "old execution remained registered");

    auto replacement = *bridge.open_execution();
    auto current = *bridge.subscribe(replacement, 9);
    check(replacement != run && !bridge.poll(batch[0], replacement, pending), "reopened execution accepted old route");
    check(current.notify() == Publish::Queued, "replacement not queued");
    bridge.close();
    check(readable(watch.descriptor()) && bridge.drain(batch).closed && !bridge.open_execution() &&
          current.notify() == Publish::Closed, "bridge did not close");
}

void source_change_isolated() {
    Bridge bridge(1);
    const auto run = *bridge.open_execution();
    const auto original = *bridge.subscribe(run, 7);
    const auto replacement = std::make_shared<ExternalSignal>();
    Clock clock;
    PendingRequests pending(clock);
    int phases = 0;
    PendingOperation op;
    op.wait_source = original.wait_source();
    op.attempt_phase = [&](WaitSource& wait, bool, bool) -> std::optional<HostCompletion> {
        if (++phases == 1) {
            wait = ExternalWait{replacement};
            return std::nullopt;
        }
        return value(8);
    };
    pending.add(7, std::move(op), true);
    std::array<Bridge::Route, 1> route;
    check(original.notify() == Publish::Queued && bridge.drain(route).count == 1, "first phase wake missing");
    check(!bridge.poll(route[0], run, pending) && phases == 1, "phase did not transition");
    replacement->signal();
    check(original.notify() == Publish::Queued && bridge.drain(route).count == 1 &&
          !bridge.poll(route[0], run, pending) && phases == 1, "stale wake consumed replacement source");
    check(bridge.retire(run, 7), "old phase retirement failed");
    const auto done = pending.poll();
    check(done.size() == 1 && done[0].sequence == 7 && done[0].completion.value.bits == 8 && phases == 2,
          "replacement signal lost or rerouted");
}

void bounded_batches_and_publish_races() {
    constexpr std::size_t count = Bridge::max_batch + 7;
    Bridge bridge(count);
    const auto run = *bridge.open_execution();
    const auto watch = bridge.watch();
    Clock clock;
    PendingRequests pending(clock);
    std::vector<Bridge::Publisher> senders;
    int attempts = 0;
    for (std::size_t i = 0; i < count; ++i) {
        senders.push_back(*bridge.subscribe(run, i));
        pending.add(i, operation(senders.back(), i, attempts), true);
    }
    std::vector<std::jthread> workers;
    // First send each operation once. A subsequent publication can race the
    // reactor across the next-phase or retirement boundary.
    for (int w = 0; w < 4; ++w) workers.emplace_back([&, w] {
        for (std::size_t i = w; i < count; i += 4) static_cast<void>(senders[i].notify());
    });
    workers.clear();
    std::array<Bridge::Route, count> routes;
    auto first = bridge.drain(routes);
    check(first.count == Bridge::max_batch && readable(watch.descriptor()), "oversized batch consumed every event");
    for (int w = 0; w < 4; ++w) workers.emplace_back([&, w] {
        for (std::size_t i = w; i < count; i += 4) static_cast<void>(senders[i].notify());
    });
    std::array<bool, count> delivered{};
    unsigned seen = 0;
    for (auto ready = first; ready.count; ready = bridge.drain(routes)) {
        for (std::size_t i = 0; i < ready.count; ++i) {
            auto answer = bridge.poll(routes[i], run, pending);
            if (!answer) continue;
            const auto seq = answer->sequence;
            check(seq < count && !delivered[seq] && answer->completion.value.bits == seq, "duplicate or corrupt route");
            delivered[seq] = true;
            ++seen;
            check(bridge.retire(run, seq), "retire failed");
        }
    }
    workers.clear();
    check(seen == count && attempts == count && pending.empty() && !readable(watch.descriptor()),
          "concurrent publishers missed or duplicated an answer");
}

} // namespace

int main() {
    try {
        out_of_order_and_native();
        cancel_expire_and_close();
        source_change_isolated();
        bounded_batches_and_publish_races();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
