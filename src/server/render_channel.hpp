#pragma once

#include "platform/process.hpp"
#include "platform/socket.hpp"
#include "platform/text.hpp"

#ifdef _WIN32
#include "platform/windows.hpp"
#else
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <span>
#include <stdexcept>

namespace neura::server::render {

// A private, one-use socket between two instances of the same executable.
// Native uint64 words: protocol, image size, route size, steps, history;
// then image and route. The only reply is a length and a UI continuation.
// In particular there is no API for the worker to make host service calls.
using Request = std::array<std::uint64_t, 5>;
inline constexpr std::uint64_t protocol = 1;
inline constexpr std::size_t max_transfer = 4u << 20;
using Clock = std::chrono::steady_clock;
inline constexpr auto timeout = std::chrono::seconds(3);

struct Socket {
    explicit Socket(platform::native_socket descriptor) : value(descriptor) {}
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() { close(); }
    void close() {
        if (value != platform::invalid_socket) platform::close_socket(value);
        value = platform::invalid_socket;
    }
    platform::native_socket value;
};

class Channel {
public:
    Channel(platform::native_socket socket, Clock::time_point end) : socket_(socket), end_(end) {
        if (!platform::set_nonblocking(socket)) fail();
#ifdef SO_NOSIGPIPE
        const int on = 1;
        if (::setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on))) fail();
#endif
    }

    void send(const void* data, std::size_t size) {
        auto* bytes = static_cast<const char*>(data);
        transfer(size, [&](std::size_t offset, int count) {
#ifdef MSG_NOSIGNAL
            return ::send(socket_, bytes + offset, count, MSG_NOSIGNAL);
#else
            return ::send(socket_, bytes + offset, count, 0);
#endif
        }, platform::poll_out);
    }

    void receive(void* data, std::size_t size) {
        auto* bytes = static_cast<char*>(data);
        transfer(size, [&](std::size_t offset, int count) {
            return ::recv(socket_, bytes + offset, count, 0);
        }, platform::poll_in);
    }

private:
    [[noreturn]] static void fail() { throw std::runtime_error("render channel failed"); }

    template<class Operation>
    void transfer(std::size_t size, Operation operation, short events) {
        for (std::size_t offset = 0; offset < size;) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(end_ - Clock::now());
            if (left.count() <= 0) fail();
            const auto n = operation(offset, static_cast<int>(std::min<std::size_t>(size - offset, 65536)));
            if (n > 0) {
                offset += static_cast<std::size_t>(n);
                continue;
            }
            if (n == 0) fail();
            const auto error = platform::last_socket_error();
            if (error.interrupted()) continue;
            if (!error.would_block()) fail();
            platform::PollItem item{socket_, events, 0};
            const int result = platform::poll({&item, 1}, static_cast<int>(left.count()));
            if (result < 0 && platform::last_socket_error().interrupted()) continue;
            if (result <= 0 || !(item.revents & events)) fail();
        }
    }

    platform::native_socket socket_;
    Clock::time_point end_;
};

inline std::string run(const std::filesystem::path& executable, std::span<const std::uint8_t> image,
                       std::string_view location, bool history, std::uint64_t steps) {
    const auto deadline = Clock::now() + timeout;
    std::error_code error;
    const auto pair = platform::socket_pair(error);
    if (error) throw std::system_error(error);
    Socket host{pair[0]}, child{pair[1]};
    platform::Spawn spawn;
    spawn.program = executable;
    spawn.arguments = {platform::native_utf8_path(executable), "--render-worker"};
    spawn.environment.emplace(); // No configuration, loader overrides, or inherited environment.
    spawn.job = platform::JobMode::kill_on_close;
    spawn.output = spawn.error = platform::Stdio::null();
#ifdef _WIN32
    spawn.input = platform::Stdio::null();
    spawn.inherit.push_back(reinterpret_cast<platform::native_file>(child.value));
    spawn.arguments.push_back(std::to_string(child.value));
#else
    spawn.input = platform::Stdio::from(child.value);
#endif
    auto worker = platform::Process::start(spawn);
    child.close();
    Channel channel(host.value, deadline);
    const Request request{protocol, image.size(), location.size(), steps, history};
    channel.send(request.data(), request.size() * sizeof(request[0]));
    channel.send(image.data(), image.size());
    channel.send(location.data(), location.size());
    std::uint64_t size;
    channel.receive(&size, sizeof(size));
    if (!size || size > max_transfer) return {};
    std::string data(static_cast<std::size_t>(size), '\0');
    channel.receive(data.data(), data.size());
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
    if (left.count() <= 0) return {};
    const auto status = worker.wait(left);
    if (!status || !status->success()) return {};
    return data;
}

} // namespace neura::server::render
