#include "nvm/dns_blocking.hpp"

#include <iostream>
#include <stdexcept>

#ifndef NEURA_NUMERIC_ADDRESSES_ONLY
#include "nvm/posix_tcp_resolution.hpp"
#include "nvm/driver.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <semaphore>
#include <thread>
#endif

using namespace neura::nvm;
using namespace neura::nvm::provider;
using namespace std::chrono_literals;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

#ifndef NEURA_NUMERIC_ADDRESSES_ONLY
namespace {
std::atomic<bool> park_lookup{false};
std::atomic<bool> fail_lookup{false};
bool hold_connection = false;
int held_fd = -1;
std::binary_semaphore entered{0}, release_lookup{0};
}

extern "C" int __real_getaddrinfo(const char*, const char*, const addrinfo*, addrinfo**);
extern "C" int __wrap_getaddrinfo(const char* host, const char* port, const addrinfo* hints, addrinfo** output) {
    if (park_lookup.exchange(false)) {
        entered.release();
        if (!release_lookup.try_acquire_for(3s)) return EAI_AGAIN;
    }
    if (fail_lookup.exchange(false)) return EAI_AGAIN;
    return __real_getaddrinfo(host, port, hints, output);
}

extern "C" int __real_connect(int, const sockaddr*, socklen_t);
extern "C" int __wrap_connect(int fd, const sockaddr* address, socklen_t size) {
    if (!hold_connection) return __real_connect(fd, address, size);
    held_fd = fd;
    errno = EINPROGRESS;
    return -1;
}

extern "C" int __real_poll(pollfd*, nfds_t, int);
extern "C" int __wrap_poll(pollfd* fds, nfds_t n, int timeout) {
    auto result = __real_poll(fds, n, timeout);
    if (result > 0 && hold_connection) {
        for (nfds_t i = 0; i < n; ++i)
            if (fds[i].fd == held_fd && fds[i].revents) {
                fds[i].revents = 0;
                --result;
            }
    }
    return result;
}

// What poll() is where the compiler knows the size of the list (glibc's
// _FORTIFY_SOURCE), as in a sanitizer build.
extern "C" int __wrap___poll_chk(pollfd* fds, nfds_t n, int timeout, std::size_t room) {
    check(n <= room / sizeof(pollfd), "poll past its list");
    return __wrap_poll(fds, n, timeout);
}

template<typename Ready>
void until(Ready ready) {
    const auto limit = BlockingPool::Clock::now() + 2s;
    while (!ready()) {
        check(BlockingPool::Clock::now() < limit, "timeout");
        std::this_thread::sleep_for(1ms);
    }
}

BlockingPool::Ticket begin(BlockingPool& pool, std::string host, int port, bool passive,
                           std::optional<BlockingPool::Clock::time_point> deadline = {}) {
    auto request = std::get<BlockingPool::Submission>(submit_tcp_dns(pool, std::move(host), port, passive, deadline));
    check(request.status == BlockingPool::Admission::Accepted, "DNS request refused");
    return std::move(*request.ticket);
}

void compare(BlockingPool& pool, std::string host, int port, bool passive) {
    PosixTcpAddresses expected;
    const auto error = resolve_tcp_posix(host, port, passive, expected);
    auto ticket = begin(pool, host, port, passive);
    until([&] { return ticket.physically_finished(); });
    auto result = ticket.take();
    check(result && result->outcome == BlockingPool::Outcome::Completed && result->answer, "DNS failed to settle");
    check(result->answer->success == !error, "different success code");
    if (error) {
        check(result->answer->value.bits == *error, "different DNS error");
        return;
    }
    const auto& rows = result->answer->value.elements;
    std::size_t i = 0;
    for (auto* at = expected.list; at; at = at->ai_next, ++i) {
        check(i < rows.size(), "missing address");
        const auto& row = rows[i];
        check(row.bits == static_cast<std::uint64_t>(at->ai_family) &&
              row.bytes == std::string(reinterpret_cast<const char*>(at->ai_addr), at->ai_addrlen) &&
              row.elements.size() == 2 && row.elements[0].bits == static_cast<std::uint64_t>(at->ai_socktype) &&
              row.elements[1].bits == static_cast<std::uint64_t>(at->ai_protocol), "different address or order");
    }
    check(i != 0 && i == rows.size(), "different address count");
}
class Clock final : public TaskClock {
public:
    std::int64_t now() override { return time; }
    void wait_until(std::int64_t deadline) override { time = deadline; }
    bool virtual_time() const override { return true; }
    std::int64_t time = 0;
};

void resolve_integration() {
    const auto pool = std::make_shared<BlockingPool>(1, 1);
    StringSink output, error;
    StringSource input("");
    Capabilities cap;
    cap.net = true;
    StandardServices enabled(output, error, input, cap), denied(output, error, input, {});
    HostRegistry live, restricted;
    enabled.register_all(live);
    denied.register_all(restricted);
    auto* resolve = live.find("neura.net.resolve", 1);
    check(resolve && !resolve->overlapping(), "unconfigured resolver changed");
    enabled.attach_post_fork_dns_pool(pool);
    denied.attach_post_fork_dns_pool(pool);
    check(resolve->overlapping() && !resolve->cancellable(), "expected v1 overlap without cancellation");
    const auto request = [](std::string name, std::uint64_t family) {
        HostRequest req;
        req.arguments = {{0, std::move(name)}, {family, {}}};
        return req;
    };
    const auto reject = [&](HostRequest req, std::uint32_t code) {
        const auto result = std::get<HostCompletion>(resolve->begin(req));
        check(!result.success && result.value.bits == code, "wrong resolver rejection");
    };
    auto local = request("localhost", 0);
    auto refused = restricted.find("neura.net.resolve", 1)->begin(local);
    check(std::get<HostCompletion>(refused).value.bits == host_error::capability_denied, "resolver bypassed grant");
    reject(request("127.1", 0), host_error::not_found);
    reject(request("localhost", 1), host_error::invalid_input);
    reject(request(std::string("a\0b", 3), 4), host_error::invalid_input);
    reject(request(std::string(max_tcp_dns_host_bytes + 1, 'x'), 0), host_error::invalid_input);
    Clock clock;
    PendingRequests pending(clock);
    for (auto req : {local, request("127.0.0.1", 4), request("::1", 6), request("::1", 4)}) {
        auto reference = resolve->invoke(req);
        auto started = resolve->begin(req);
        check(std::holds_alternative<PendingOperation>(started), "resolver blocked the driver");
        pending.add(10, std::move(started), false);
        std::vector<PendingRequests::Done> done;
        until([&] { done = pending.poll(); return !done.empty(); });
        check(done.size() == 1 && done.front().completion.success == reference.success &&
              done.front().completion.value == reference.value, "resolution changed address order or error");
    }
    enabled.set_request_deadline(10);
    park_lookup = true;
    pending.add(11, resolve->begin(local), false);
    check(entered.try_acquire_for(2s), "system resolver never started");
    auto queued = begin(*pool, "localhost", 80, false);
    reject(local, host_error::busy);
    pending.add(12, HostCompletion::ok(), false);
    auto sibling = pending.poll();
    check(sibling.size() == 1 && sibling.front().sequence == 12, "stalled lookup blocked a sibling");
    clock.time = 10;
    auto expired = pending.poll();
    check(expired.size() == 1 && expired.front().sequence == 11 &&
          expired.front().completion.value.bits == host_error::timed_out, "driver deadline lost");
    release_lookup.release();
    until([&] { return queued.physically_finished(); });
    check(pending.poll().empty(), "late resolution escaped into another request");
    local.now = 10;
    reject(local, host_error::timed_out);
}

void provider_integration() {
    struct Listener {
        int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        ~Listener() { if (fd >= 0) ::close(fd); }
    } listener;
    check(listener.fd >= 0, "socket refused");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof address;
    check(::bind(listener.fd, reinterpret_cast<const sockaddr*>(&address), len) == 0 &&
          ::getsockname(listener.fd, reinterpret_cast<sockaddr*>(&address), &len) == 0 &&
          ::listen(listener.fd, 8) == 0, "loopback listener failed");

    const auto pool = std::make_shared<BlockingPool>(1, 1);
    StringSink output, error;
    StringSource input("");
    Capabilities cap;
    cap.net = true;
    StandardServices enabled(output, error, input, cap), baseline(output, error, input, cap),
        denied(output, error, input, {});
    enabled.attach_post_fork_dns_pool(pool);
    denied.attach_post_fork_dns_pool(pool);
    try {
        enabled.attach_post_fork_dns_pool(pool);
        throw std::runtime_error("replaced installed pool");
    } catch (const std::invalid_argument&) {}
    HostRegistry live, old, restricted;
    enabled.register_all(live);
    baseline.register_all(old);
    denied.register_all(restricted);
    const auto service = [](HostRegistry& registry) -> HostService& {
        auto* provider = registry.find("neura.net.connect", 2);
        check(provider != nullptr, "connect service missing");
        return *provider;
    };
    const auto request = [&](std::string host, std::uint64_t timeout = 0) {
        HostRequest req;
        req.arguments = {{0, std::move(host)}, {ntohs(address.sin_port), {}}, {timeout, {}}};
        return req;
    };
    const auto connect = [&](HostRegistry& registry, HostRequest req) {
        Clock clock;
        PendingRequests pending(clock);
        pending.add(17, service(registry).begin(req), true);
        std::vector<PendingRequests::Done> done;
        until([&] { done = pending.poll(); return !done.empty(); });
        check(done.size() == 1 && done.front().sequence == 17 && pending.empty(), "more than one completion");
        return std::move(done.front().completion);
    };
    const auto accept = [&] {
        pollfd waiter{listener.fd, POLLIN, 0};
        check(::poll(&waiter, 1, 1000) == 1, "missing loopback connection");
        const int fd = ::accept(listener.fd, nullptr, nullptr);
        check(fd >= 0, "loopback accept failed");
        ::close(fd);
    };

    auto legacy = connect(old, request("localhost"));
    check(legacy.success, "legacy TCP connect failed");
    accept();
    auto async = connect(live, request("localhost"));
    check(async.success && async.value == legacy.value, "async TCP connect result differs");
    accept();
    enabled.end_run();
    check(enabled.open_sockets() == 0, "run teardown retained connected descriptor");
    check(connect(restricted, request("localhost")).value.bits == host_error::capability_denied,
          "opt-in bypassed network capability");
    check(connect(live, request(std::string(max_tcp_dns_host_bytes + 1, 'x'))).value.bits == host_error::invalid_input,
          "oversize host admitted");
    fail_lookup = true;
    check(connect(live, request("localhost")).value.bits == host_error::timed_out, "DNS error mapping changed");

    for (const bool expire : {false, true}) {
        // Gate only the DNS worker, then cancel/expire in the driver. A
        // second active service request uses the last DNS queue slot.
        park_lookup = true;
        Clock clock;
        PendingRequests pending(clock);
        pending.add(1, service(live).begin(request("localhost", 10)), true);
        check(entered.try_acquire_for(2s), "TCP DNS phase did not begin");
        auto queued = begin(*pool, "localhost", 80, false);
        check(connect(live, request("localhost")).value.bits == host_error::busy, "full DNS pool did not refuse");
        if (expire) clock.time = 10;
        else pending.cancel(1);
        auto done = pending.poll();
        check(done.size() == 1 && done[0].completion.value.bits ==
                  (expire ? host_error::timed_out : host_error::cancelled),
              "DNS phase cancellation/expiry not delivered");
        check(enabled.open_sockets() == 0, "DNS phase unexpectedly opened a socket");
        release_lookup.release();
        until([&] { return queued.physically_finished(); });
        check(pending.poll().empty(), "late DNS answer delivered");
    }

    for (const bool expire : {false, true}) {
        // Capture the seam after DNS has staged its result, exactly before
        // the driver would otherwise be able to open its first socket.
        auto op = std::get<PendingOperation>(service(live).begin(request("localhost", 10)));
        until([&] {
            check(!op.attempt_phase(op.wait_source, false, false), "staging completed the TCP request");
            return std::holds_alternative<std::monostate>(op.wait_source);
        });
        hold_connection = true;
        held_fd = -1;
        Clock clock;
        PendingRequests pending(clock);
        pending.add(3, std::move(op), true);
        if (expire) clock.time = 10;
        else pending.cancel(3);
        auto done = pending.poll();
        check(done.size() == 1 && done[0].completion.value.bits ==
                  (expire ? host_error::timed_out : host_error::cancelled), "handoff cancellation/expiry failed");
        check(held_fd == -1, "a cancelled or expired handoff opened a socket");
        hold_connection = false;
    }

    for (const bool expire : {false, true}) {
        // Script the native connect as in progress while retaining a real
        // owned descriptor. Dispatch while writable is inhibited in this
        // test to exercise timeout and cancellation at a stable boundary.
        hold_connection = true;
        held_fd = -1;
        Clock clock;
        PendingRequests pending(clock, IoBackend::Poll);
        pending.add(2, service(live).begin(request("localhost", 10)), true);
        until([&] { check(pending.poll().empty(), "controlled native connect finished"); return held_fd >= 0; });
        if (expire) clock.time = 10;
        else pending.cancel(2);
        auto done = pending.poll();
        check(done.size() == 1 && done[0].completion.value.bits ==
                  (expire ? host_error::timed_out : host_error::cancelled), "native cancellation/expiry failed");
        check(::fcntl(held_fd, F_GETFD) < 0 && errno == EBADF && enabled.open_sockets() == 0,
              "cancelled native connect leaked its descriptor");
        hold_connection = false;
    }
}

#endif

int main() {
    try {
        BlockingPool pool(1, 1);
#ifdef NEURA_NUMERIC_ADDRESSES_ONLY
        check(std::holds_alternative<DnsUnsupported>(submit_tcp_dns(pool, "localhost", 80, false)),
              "numeric-only build accepted threaded DNS");
#else
        resolve_integration();
        provider_integration();
        compare(pool, "localhost", 8080, false);
        compare(pool, "127.0.0.1", 65535, false);
        compare(pool, "", 0, true);
        compare(pool, "127.1", 80, false); // rejected before lookup

        const auto rejected = [&](std::string host, int port, auto deadline) {
            return std::get<BlockingPool::Submission>(submit_tcp_dns(pool, std::move(host), port, false, deadline)).status;
        };
        const auto now = BlockingPool::Clock::now();
        check(rejected(std::string("local\0host", 10), 80, std::nullopt) == BlockingPool::Admission::Invalid,
              "accepted embedded NUL");
        check(rejected("localhost", 65536, std::nullopt) == BlockingPool::Admission::Invalid, "accepted invalid port");
        check(rejected("localhost", 80, now - 1s) == BlockingPool::Admission::Expired, "accepted expired request");

        park_lookup = true;
        auto active = begin(pool, "localhost", 80, false);
        check(entered.try_acquire_for(2s), "lookup not started");
        auto expiring = begin(pool, "localhost", 80, false, BlockingPool::Clock::now() + 10ms);
        check(rejected("localhost", 80, std::nullopt) == BlockingPool::Admission::Full, "DNS pool exceeded capacity");
        active.cancel();
        auto cancelled = active.take();
        check(cancelled && cancelled->outcome == BlockingPool::Outcome::Cancelled && !active.physically_finished(),
              "logical cancellation joined the physical lookup");
        std::optional<BlockingPool::Result> expired;
        until([&] { expired = expiring.take(); return expired.has_value(); });
        check(expired->outcome == BlockingPool::Outcome::Expired && !expiring.physically_finished(),
              "late lookup did not expire while queued");
        release_lookup.release();
        pool.shutdown();
        check(active.physically_finished() && expiring.physically_finished() && !active.take() && !expiring.take(),
              "late lookup published another answer or failed cleanup");
#endif
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
