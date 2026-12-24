#pragma once

// Private to the server's .cpp files: the stream of one connected TCP socket.

#include "platform/blocking_hook.hpp"
#include "server/http_socket.hpp"

#include <algorithm>
#include <array>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace neura::server::http {
namespace tcp_io {

// The calls that differ between the hosts: Winsock reports its errors
// through WSAGetLastError and closes a socket with closesocket.
#ifdef _WIN32
inline void close_socket(platform::native_socket descriptor) { (void)platform::close_socket(descriptor); }
inline int receive(platform::native_socket descriptor, std::span<char> output) {
    return socket_io::recv(descriptor, output.data(), output.size());
}
inline bool interrupted() { return platform::last_socket_error().interrupted(); }
inline bool would_block() { return platform::last_socket_error().would_block(); }
inline bool shutdown_writes(platform::native_socket descriptor) { return ::shutdown(descriptor, SD_SEND) == 0; }
#else
inline void close_socket(int descriptor) { ::close(descriptor); }
inline ssize_t receive(int descriptor, std::span<char> output) {
    return ::recv(descriptor, output.data(), output.size(), 0);
}
inline bool interrupted() { return errno == EINTR; }
inline bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK; }
inline bool shutdown_writes(int descriptor) { return ::shutdown(descriptor, SHUT_WR) == 0; }
#endif

} // namespace tcp_io

// Owns the socket. Every call tries the socket first and waits only when it
// would block, after before_blocking().
class TcpStream : public ConnectionStream {
public:
    explicit TcpStream(platform::native_socket descriptor) : descriptor_(descriptor) {}
    TcpStream(const TcpStream&) = delete;
    TcpStream& operator=(const TcpStream&) = delete;
    ~TcpStream() override { tcp_io::close_socket(descriptor_); }

    StreamRead read(std::span<char> output, ConnectionClock::time_point deadline) override {
        return read(output, deadline, no_wake);
    }

    StreamRead read(std::span<char> output, ConnectionClock::time_point deadline, WakeDescriptor wake) override {
        while (ConnectionClock::now() < deadline) {
            const auto count = tcp_io::receive(descriptor_, output);
            if (count > 0) return {StreamStatus::Ready, static_cast<std::size_t>(count)};
            if (count == 0) return {StreamStatus::End};
            if (tcp_io::interrupted()) continue;
            if (!tcp_io::would_block()) return {StreamStatus::Failed};
            platform::before_blocking();
            const auto status = socket_io::wait_for(descriptor_, POLLIN, deadline, wake);
            if (status != StreamStatus::Ready) return {status};
        }
        return {StreamStatus::TimedOut};
    }

    // The client sends its next request only once it has this response, so
    // a recv now would find nothing (EAGAIN) and wait anyway: wait first. The
    // wait answers as read()'s own does, TimedOut past `deadline` included.
    StreamRead read_after_response(std::span<char> output, ConnectionClock::time_point deadline) override {
        platform::before_blocking();
        const auto status = socket_io::wait_for(descriptor_, POLLIN, deadline);
        if (status != StreamStatus::Ready) return {status};
        return read(output, deadline, no_wake);
    }

    StreamStatus write_all(std::string_view input, ConnectionClock::time_point deadline) override {
        while (!input.empty()) {
            if (ConnectionClock::now() >= deadline) return StreamStatus::TimedOut;
            const auto count = socket_io::send(descriptor_, input.data(), input.size());
            if (count > 0) {
                input.remove_prefix(static_cast<std::size_t>(count));
                continue;
            }
            if (count == 0) return StreamStatus::Failed;
            if (tcp_io::interrupted()) continue;
            if (!tcp_io::would_block()) return StreamStatus::Failed;
            platform::before_blocking();
            const auto status = socket_io::wait_for(descriptor_, POLLOUT, deadline);
            if (status != StreamStatus::Ready) return status;
        }
        return StreamStatus::Ready;
    }

#ifndef _WIN32
    // The three from where they are, with one call unless the socket is full.
    StreamStatus write_framed(std::string_view before, std::string_view body, std::string_view after,
                              ConnectionClock::time_point deadline) override {
        std::array<std::string_view, 3> pieces{before, body, after};
        for (;;) {
            std::array<iovec, 3> parts;
            std::size_t count = 0;
            for (const auto piece : pieces) {
                if (!piece.empty()) parts[count++] = {const_cast<char*>(piece.data()), piece.size()};
            }
            if (count == 0) return StreamStatus::Ready;
            if (ConnectionClock::now() >= deadline) return StreamStatus::TimedOut;
            const auto sent = socket_io::send(descriptor_, std::span(parts).first(count));
            if (sent > 0) {
                auto left = static_cast<std::size_t>(sent);
                for (auto& piece : pieces) {
                    const auto taken = std::min(left, piece.size());
                    piece.remove_prefix(taken);
                    left -= taken;
                }
                continue;
            }
            if (sent == 0) return StreamStatus::Failed;
            if (tcp_io::interrupted()) continue;
            if (!tcp_io::would_block()) return StreamStatus::Failed;
            platform::before_blocking();
            const auto status = socket_io::wait_for(descriptor_, POLLOUT, deadline);
            if (status != StreamStatus::Ready) return status;
        }
    }
#endif

    // How long, and for how many bytes, a closed exchange still reads.
    static constexpr std::chrono::milliseconds linger_time{100};
    static constexpr std::size_t linger_bytes = 64 * 1024;

    void close_after_response() override {
        // RFC 9112 recommends a half-close first so unread pipelined data does
        // not reset the TCP connection before the last response is received.
        if (!tcp_io::shutdown_writes(descriptor_)) return;
        const auto deadline = ConnectionClock::now() + linger_time;
        std::array<char, 4096> discarded;
        std::size_t budget = linger_bytes;
        while (budget != 0) {
            const auto input = read(std::span(discarded).first(std::min(budget, discarded.size())), deadline);
            if (input.status != StreamStatus::Ready) return;
            budget -= input.size;
        }
    }

    platform::native_socket descriptor() const { return descriptor_; }

private:
    platform::native_socket descriptor_;
};

} // namespace neura::server::http
