#include "dns_blocking.hpp"

#if defined(__linux__) && !defined(NEURA_NUMERIC_ADDRESSES_ONLY)
#include "posix_tcp_resolution.hpp"
#include <netinet/in.h>

namespace neura::nvm::provider {
namespace {

HostCompletion run_resolver(HostValue input) {
    PosixTcpAddresses addresses;
    const auto port = static_cast<std::int32_t>(input.bits & 0xffff);
    const bool passive = (input.bits >> 16) != 0;
    if (const auto error = resolve_tcp_posix(input.bytes, port, passive, addresses))
        return HostCompletion::failed(HostValue{*error, {}});
    HostValue result;
    for (const auto* at = addresses.list; at; at = at->ai_next) {
        // The getaddrinfo list belongs wholly to this worker. Copy values
        // out and release the list before publishing to the runtime.
        if (result.elements.size() >= max_tcp_dns_addresses || !at->ai_addr ||
            (at->ai_family == AF_INET && at->ai_addrlen != sizeof(sockaddr_in)) ||
            (at->ai_family == AF_INET6 && at->ai_addrlen != sizeof(sockaddr_in6)) ||
            (at->ai_family != AF_INET && at->ai_family != AF_INET6) || at->ai_socktype != SOCK_STREAM)
            return HostCompletion::failed(HostValue{host_error::other, {}});
        HostValue address{static_cast<std::uint64_t>(at->ai_family),
                          std::string(reinterpret_cast<const char*>(at->ai_addr), at->ai_addrlen)};
        address.elements = {{static_cast<std::uint64_t>(at->ai_socktype), {}},
                            {static_cast<std::uint64_t>(at->ai_protocol), {}}};
        result.elements.push_back(std::move(address));
    }
    return HostCompletion::ok(std::move(result));
}

} // namespace
} // namespace neura::nvm::provider
#endif

namespace neura::nvm::provider {

DnsSubmission submit_tcp_dns([[maybe_unused]] BlockingPool& dns, [[maybe_unused]] std::string host,
                             [[maybe_unused]] std::int32_t port, [[maybe_unused]] bool passive,
                             [[maybe_unused]] std::optional<BlockingPool::Clock::time_point> deadline) {
#if defined(__linux__) && !defined(NEURA_NUMERIC_ADDRESSES_ONLY)
    if (port < 0 || port > 65535 || host.size() > max_tcp_dns_host_bytes || (host.empty() && !passive) || host.find('\0') != std::string::npos)
        return BlockingPool::Submission{BlockingPool::Admission::Invalid, {}};
    const auto bits = static_cast<std::uint64_t>(port) | (static_cast<std::uint64_t>(passive) << 16);
    return dns.submit(run_resolver, HostValue{bits, std::move(host)}, deadline);
#else
    return DnsUnsupported{};
#endif
}

} // namespace neura::nvm::provider
