#include "nvm/dns_blocking.hpp"

#include <iostream>
#include <stdexcept>

#ifndef NEURA_NUMERIC_ADDRESSES_ONLY
#include "nvm/posix_tcp_resolution.hpp"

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
std::binary_semaphore entered{0}, release_lookup{0};
}

extern "C" int __real_getaddrinfo(const char*, const char*, const addrinfo*, addrinfo**);
extern "C" int __wrap_getaddrinfo(const char* host, const char* port, const addrinfo* hints, addrinfo** output) {
    if (park_lookup.exchange(false)) {
        entered.release();
        if (!release_lookup.try_acquire_for(3s)) return EAI_AGAIN;
    }
    return __real_getaddrinfo(host, port, hints, output);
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
#endif

int main() {
    try {
        BlockingPool pool(1, 1);
#ifdef NEURA_NUMERIC_ADDRESSES_ONLY
        check(std::holds_alternative<DnsUnsupported>(submit_tcp_dns(pool, "localhost", 80, false)),
              "numeric-only build accepted threaded DNS");
#else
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
