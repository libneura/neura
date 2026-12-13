#include "nvm/reactor_wakeup.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <iostream>
#include <poll.h>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <vector>
#include <fcntl.h>
#include <sys/epoll.h>
#include <unistd.h>

namespace {
using namespace neura::nvm;
using namespace std::chrono_literals;
using Publish = ReactorWakeup::Publish;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

class Fd {
public:
    explicit Fd(int descriptor) : fd(descriptor) { require(fd >= 0, "fd unavailable"); }
    ~Fd() { ::close(fd); }
    Fd(const Fd&) = delete;
    int fd;
};

bool readable(int fd, int timeout = 0) {
    pollfd event{fd, POLLIN, 0};
    const int status = ::poll(&event, 1, timeout);
    require(status >= 0 && !(event.revents & (POLLERR | POLLNVAL | POLLHUP)), "invalid poll result");
    return (event.revents & POLLIN) != 0;
}

void bounded_fairness() {
    ReactorWakeup mailbox(3), other_run(1);
    auto watch = mailbox.watch();
    const auto first = *mailbox.subscribe();
    const auto second = *mailbox.subscribe();
    const auto third = *mailbox.subscribe();
    const auto unrelated = *other_run.subscribe();
    require(!mailbox.subscribe(), "bounded capacity exceeded");
    require(!mailbox.retire(unrelated.key()) && !mailbox.active(unrelated.key()) && first.key() != unrelated.key(),
            "operation from another run aliased");
    const Fd epoll(::epoll_create1(EPOLL_CLOEXEC));
    int fds[2];
    require(::pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0, "pipe failed");
    const Fd read_pipe(fds[0]), write_pipe(fds[1]);
    epoll_event watch_event{}, io_event{};
    watch_event.events = io_event.events = EPOLLIN;
    watch_event.data.u64 = 1;
    io_event.data.u64 = 2;
    require(::epoll_ctl(epoll.fd, EPOLL_CTL_ADD, watch.descriptor(), &watch_event) == 0 &&
            ::epoll_ctl(epoll.fd, EPOLL_CTL_ADD, read_pipe.fd, &io_event) == 0, "register failed");
    require(!readable(watch.descriptor()), "empty mailbox signaled");
    require(first.notify() == Publish::Queued && first.notify() == Publish::Coalesced &&
            second.notify() == Publish::Queued && third.notify() == Publish::Queued, "publication not coalesced");
    std::array<ReactorWakeup::Key, 1> one;
    require(mailbox.drain(one).count == 1 && one[0] == first.key(), "first queued key not served");
    require(first.notify() == Publish::Queued && ::write(write_pipe.fd, "a", 1) == 1, "queue and pipe publish failed");

    bool saw_pipe = false, saw_wake = false;
    for (int i = 0; i < 4 && (!saw_pipe || !saw_wake); ++i) {
        epoll_event event{};
        require(::epoll_wait(epoll.fd, &event, 1, 100) == 1, "native work missed while queue was ready");
        if (event.data.u64 == 2) saw_pipe = true;
        if (event.data.u64 == 1) saw_wake = true;
    }
    require(saw_pipe && saw_wake && readable(watch.descriptor()), "epoll did not interleave mailbox and pipe");

    for (const auto* expected : {&second, &third, &first}) {
        require(mailbox.drain(one).count == 1 && one[0] == expected->key(), "persistent key jumped FIFO");
    }
    require(!readable(watch.descriptor()) && mailbox.drain(one).count == 0, "last drain left a wake storm");
    require(first.notify() == Publish::Queued && mailbox.retire(first.key()), "unable to retire ready key");
    require(!readable(watch.descriptor()), "retired last key left stale readiness");
    const auto replacement = *mailbox.subscribe();
    require(first.key() != replacement.key() && first.notify() == Publish::Retired, "reused slot accepted stale publisher");
    require(replacement.notify() == Publish::Queued && mailbox.drain(one).count == 1 &&
            one[0] == replacement.key() && mailbox.active(replacement.key()), "replacement did not wake");
}

void contention() {
    constexpr int producers = 4;
    constexpr unsigned rounds = 600;
    ReactorWakeup mailbox(producers);
    const auto watch = mailbox.watch();
    std::vector<ReactorWakeup::Publisher> publisher;
    for (int i = 0; i < producers; ++i) publisher.push_back(*mailbox.subscribe());
    std::array<std::atomic<unsigned>, producers> observed{};
    std::atomic<bool> stop{false}, failed{false};
    std::vector<std::jthread> threads;
    try {
        for (int i = 0; i < producers; ++i) {
            threads.emplace_back([&, i] {
                for (unsigned epoch = 1; epoch <= rounds && !stop; ++epoch) {
                    if (publisher[i].notify() != Publish::Queued) { failed = true; return; }
                    while (observed[i].load(std::memory_order_acquire) != epoch && !stop) std::this_thread::yield();
                }
            });
        }
        std::array<ReactorWakeup::Key, 2> batch;
        for (unsigned total = 0; total < rounds * producers;) {
            require(!failed && readable(watch.descriptor(), 1000), "producer wake lost");
            const auto ready = mailbox.drain(batch);
            require(ready.count && ready.count <= batch.size() && !ready.closed, "wrong wake batch");
            for (std::size_t i = 0; i < ready.count; ++i) {
                bool seen = false;
                for (int p = 0; p < producers; ++p) if (batch[i] == publisher[p].key()) {
                    require(observed[p].fetch_add(1, std::memory_order_release) < rounds,
                            "phantom duplicate wake");
                    seen = true;
                    break;
                }
                require(seen, "unknown producer key");
                ++total;
            }
        }
    } catch (...) {
        stop = true;
        throw;
    }
    threads.clear();
    require(!failed && !readable(watch.descriptor()), "unexpected wake after acknowledgement");
}

void idle_wake() {
    ReactorWakeup mailbox(1);
    const auto registered = *mailbox.subscribe();
    const auto watch = mailbox.watch();
    std::binary_semaphore entering{0};
    std::atomic<bool> awakened{false};
    std::jthread waiting([&] {
        entering.release();
        try { awakened = readable(watch.descriptor(), 1000); } catch (...) {}
    });
    entering.acquire();
    require(registered.notify() == Publish::Queued, "idle mailbox refused");
    waiting.join();
    std::array<ReactorWakeup::Key, 1> output;
    require(awakened && mailbox.drain(output).count == 1 && output[0] == registered.key(),
            "idle eventfd wait did not wake");
}

void retire_and_close_races() {
    ReactorWakeup mailbox(1);
    const auto watch = mailbox.watch();
    for (int i = 0; i < 120; ++i) {
        const auto old = *mailbox.subscribe();
        std::binary_semaphore go{0};
        std::jthread publishing([&] { go.acquire(); static_cast<void>(old.notify()); });
        go.release();
        require(mailbox.retire(old.key()), "retire lost");
        const auto fresh = *mailbox.subscribe();
        publishing.join();
        require(!readable(watch.descriptor()) && old.notify() == Publish::Retired,
                "late old operation signaled the fresh slot");
        require(fresh.notify() == Publish::Queued && mailbox.retire(fresh.key()), "fresh operation not retired");
    }
    const auto active = *mailbox.subscribe();
    std::binary_semaphore entering{0};
    std::atomic<bool> awakened{false};
    std::jthread waiting([&] {
        entering.release();
        try { awakened = readable(watch.descriptor(), 1000); } catch (...) {}
    });
    entering.acquire();
    std::binary_semaphore notify_at_close{0};
    Publish concurrent = Publish::Retired;
    std::jthread racing([&] { notify_at_close.acquire(); concurrent = active.notify(); });
    notify_at_close.release();
    mailbox.close();
    racing.join();
    waiting.join();
    require((concurrent == Publish::Queued || concurrent == Publish::Closed) &&
            awakened && mailbox.drain({}).closed && active.notify() == Publish::Closed &&
            !mailbox.active(active.key()) && !mailbox.subscribe(), "close did not wake and retire");
}

void watch_pins_fd() {
    auto mailbox = std::make_unique<ReactorWakeup>(1);
    auto publisher = *mailbox->subscribe();
    int fd;
    {
        const auto watch = mailbox->watch();
        fd = watch.descriptor();
        mailbox.reset();
        require(readable(fd) && publisher.notify() == Publish::Closed, "watch lost its closed mailbox descriptor");
    }
    require(::fcntl(fd, F_GETFD) < 0 && errno == EBADF && publisher.notify() == Publish::Closed,
            "retired weak publisher pinned or reentered the run");
}

} // namespace

int main() {
    try {
        bounded_fairness();
        for (const auto capacity : {0u, ReactorWakeup::maximum_capacity + 1u}) {
            try {
                ReactorWakeup invalid(capacity);
                throw std::runtime_error("invalid capacity accepted");
            } catch (const std::invalid_argument&) {}
        }
        contention();
        idle_wake();
        retire_and_close_races();
        watch_pins_fd();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
