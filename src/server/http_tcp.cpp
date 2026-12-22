#include "server/http_tcp.hpp"
#include "server/http_tcp_stream.hpp"
#ifdef NEURA_SERVER_HTTP2_ENABLED
#include "server/http2_connection.hpp"
#endif

namespace neura::server::http {

ConnectionEnd serve_tcp_connection(platform::native_socket descriptor, const Responder& respond,
                                   const ConnectionLimits& limits, SocketSetup setup) {
    TcpStream stream(descriptor);
    if (!socket_io::configure(descriptor, setup)) return ConnectionEnd::StreamFailure;
#ifdef NEURA_SERVER_HTTP2_ENABLED
    if (limits.http2.cleartext) return serve_cleartext_connection(stream, respond, limits);
#endif
    return serve_connection(stream, respond, limits);
}

#ifdef __linux__
ConnectionEnd serve_observed_tcp_connection(platform::native_socket descriptor, const ObservedTcpResponder& respond,
                                            const ConnectionLimits& limits, std::stop_token close,
                                            SocketSetup setup) {
    TcpStream stream(descriptor);
    if (limits.http2.cleartext || !socket_io::configure(descriptor, setup)) return ConnectionEnd::StreamFailure;
    // Callback teardown happens before the socket owner closes the fd;
    // therefore shutdown cannot affect a subsequently reused descriptor.
    std::stop_callback stop(close, [descriptor] { (void)::shutdown(descriptor, SHUT_RDWR); });
    const TcpFailureProbe failed = [descriptor, close] {
        pollfd state{descriptor, 0, 0};
        return close.stop_requested() ||
               (::poll(&state, 1, 0) > 0 && (state.revents & (POLLHUP | POLLERR | POLLNVAL)));
    };
    return serve_connection(stream, [&respond, &failed](const RequestHead& head, RequestBody& body,
            ResponseWriter& writer, ConnectionClock::time_point deadline) {
        respond(head, body, writer, deadline, failed);
    }, limits);
}
#endif

} // namespace neura::server::http
