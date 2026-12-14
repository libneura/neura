// Linux diagnostic, not an application throughput benchmark. From the repo root:
// c++ -O2 -std=c++20 -Isrc tests/benchmarks/concurrency/epoll-idle.cpp src/nvm/pending_requests.cpp -Wl,--wrap=epoll_ctl -o /tmp/epoll-idle
// /tmp/epoll-idle
// The same source also builds against the pre-lease driver for paired runs.
// Check ctl counts before interpreting times: zero can mean a poll fallback.

#include "nvm/driver.hpp"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <stdexcept>

static unsigned controls = 0;
extern "C" int __real_epoll_ctl(int, int, int, epoll_event*);
extern "C" int __wrap_epoll_ctl(int set, int operation, int fd, epoll_event* event) {
    ++controls;
    return __real_epoll_ctl(set, operation, fd, event);
}

namespace {

using namespace neura::nvm;

struct Clock final : TaskClock {
    std::int64_t now() override { return 0; }
    void wait_until(std::int64_t) override { throw std::logic_error("unexpected timer wait"); }
};

struct Descriptor {
    int fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ~Descriptor() { if (fd >= 0) ::close(fd); }
};

template<typename Source>
void lease_if_supported(Source& source, const std::shared_ptr<Descriptor>& descriptor) {
    if constexpr (requires { source.descriptor_lease; }) source.descriptor_lease = descriptor;
}

} // namespace

int main() {
    constexpr int descriptors = 128;
    constexpr int checks = 5000;
    Clock clock;
    PendingRequests queue(clock, IoBackend::Epoll);
    for (int i = 0; i < descriptors; ++i) {
        const auto descriptor = std::make_shared<Descriptor>();
        if (descriptor->fd < 0) throw std::runtime_error("eventfd unavailable");
        PosixWait source{{descriptor->fd, PosixWait::Events::Read}};
        lease_if_supported(source, descriptor);
        PendingOperation operation;
        operation.wait_source = std::move(source);
        operation.attempt = [descriptor](bool cancelled) -> std::optional<HostCompletion> {
            if (!cancelled) throw std::logic_error("idle fd fired");
            return HostCompletion::ok();
        };
        queue.add(i, std::move(operation), true);
    }
    queue.poll();
    const auto setup = controls;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < checks; ++i) queue.poll();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto steady = controls - setup;
    const auto before_cancel = controls;
    queue.cancel(0);
    const auto done = queue.poll();
    std::printf("descriptors=%d checks=%d setup_ctl=%u steady_ctl=%u cancel_ctl=%u us_per_check=%.3f\n",
                descriptors, checks, setup, steady, controls - before_cancel,
                std::chrono::duration<double, std::micro>(elapsed).count() / checks);
    return queue.size() == descriptors - 1 && done.size() == 1 && done[0].sequence == 0 && done[0].cancelled &&
           setup == descriptors ? 0 : 1;
}
