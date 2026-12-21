#pragma once

#include "server/http_connection.hpp"

#ifdef __linux__
#include <stop_token>
#endif

namespace neura::server::http {

// Takes ownership of one accepted TCP socket (a descriptor on POSIX, a
// Winsock SOCKET on Windows), including on failure.
ConnectionEnd serve_tcp_connection(platform::native_socket descriptor, const Responder& respond,
                                   const ConnectionLimits& limits = {}, SocketSetup setup = SocketSetup::Full);
inline ConnectionEnd serve_tcp_connection(platform::native_socket descriptor, const BufferedResponder& respond,
                                          const ConnectionLimits& limits = {}) {
    return serve_tcp_connection(descriptor, buffered(respond, limits.response_bytes), limits);
}

#ifdef __linux__
// Only valid during the synchronous responder call. The observer never
// reads request bytes and does not mistake a TCP send half-close for loss.
using TcpFailureProbe = std::function<bool()>;
using ObservedTcpResponder = std::function<void(const RequestHead&, RequestBody&, ResponseWriter&,
    ConnectionClock::time_point, const TcpFailureProbe&)>;
ConnectionEnd serve_observed_tcp_connection(platform::native_socket, const ObservedTcpResponder&,
                                            const ConnectionLimits&, std::stop_token,
                                            SocketSetup setup = SocketSetup::Full);
#endif

} // namespace neura::server::http
