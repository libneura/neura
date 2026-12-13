#pragma once

#include "providers.hpp"

#include <cerrno>
#include <netdb.h>

namespace neura::nvm::provider {

bool numeric_shorthand(const std::string& host);

// getaddrinfo failures: an unknown name is NotFound.
inline std::uint32_t tcp_resolution_error(int code) {
    switch (code) {
    case EAI_NONAME:
#ifdef EAI_NODATA
#if EAI_NODATA != EAI_NONAME
    case EAI_NODATA:
#endif
#endif
        return host_error::not_found;
    case EAI_AGAIN:
        return host_error::timed_out;
    case EAI_SYSTEM:
        return host_error::from_errno(errno);
    default:
        return host_error::other;
    }
}

struct PosixTcpAddresses {
    PosixTcpAddresses() = default;
    PosixTcpAddresses(const PosixTcpAddresses&) = delete;
    PosixTcpAddresses& operator=(const PosixTcpAddresses&) = delete;
    addrinfo* list = nullptr;
    ~PosixTcpAddresses() {
        if (list != nullptr) ::freeaddrinfo(list);
    }
};

// The error of a failed resolution, or nothing when `out` holds addresses.
inline std::optional<std::uint32_t> resolve_tcp_posix(const std::string& host, std::int32_t port, bool passive, PosixTcpAddresses& out) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (passive) hints.ai_flags = AI_PASSIVE;
    const auto service = std::to_string(port);
    const char* node = passive && host.empty() ? nullptr : host.c_str();
    if (node != nullptr && numeric_shorthand(host)) return host_error::not_found;
    if (const int code = ::getaddrinfo(node, service.c_str(), &hints, &out.list); code != 0) {
        return tcp_resolution_error(code);
    }
    return std::nullopt;
}

} // namespace neura::nvm::provider
