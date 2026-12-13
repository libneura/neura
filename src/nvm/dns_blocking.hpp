#pragma once

#include "blocking_pool.hpp"

#include <string>

namespace neura::nvm::provider {

inline constexpr std::size_t max_tcp_dns_host_bytes = 255;
inline constexpr std::size_t max_tcp_dns_addresses = 128;

struct DnsUnsupported {};
using DnsSubmission = std::variant<DnsUnsupported, BlockingPool::Submission>;

// Native provider seam. Caller must provide a DNS-only, fork-free pool,
// enforce the network grant, and route driver deadlines separately. No
// implicit pool or thread creation, socket work, or trace-schema change.
// A successful completion contains (family, socket type, protocol, sockaddr
// bytes) in resolver order: family in bits, the socket bytes in bytes,
// and socket type and protocol in elements. The bytes are transient and
// platform-native, not an NVR wire format or a replay representation.
DnsSubmission submit_tcp_dns(BlockingPool& dns, std::string host, std::int32_t port, bool passive,
                             std::optional<BlockingPool::Clock::time_point> deadline = {});

} // namespace neura::nvm::provider
