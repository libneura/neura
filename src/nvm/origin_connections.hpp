#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace neura::nvm {

// EXPERIMENT (neura-server-host --experimental-origin-connections, off by
// default; docs/runtime/ServerHost.md, "Kept origin connections"): the idle
// connections to HTTP origins that the in-process requests of one service
// leave to each other. Every method may be called from any thread. A socket in
// here belongs to nobody else, and take() gives it to one caller alone.
//
// It keeps sockets, not policy: http_fetch_provider.cpp decides which exchange
// may use or leave one, and checks origin and address for each request.
class OriginConnections {
public:
    using Clock = std::chrono::steady_clock;
    struct Limits {
        std::size_t idle = 256;                    // of all origins
        std::chrono::nanoseconds idle_time = std::chrono::seconds(4);
        std::chrono::nanoseconds age = std::chrono::seconds(60);
        std::uint32_t exchanges = 1000;            // over one connection
    };
    struct Connection {
        int descriptor = -1;
        std::string address; // The peer's, numeric.
        Clock::time_point opened;
        std::uint32_t exchanges = 0; // that it has carried
    };
    struct Counts {
        std::uint64_t reused = 0, opened = 0, retried = 0;
        std::size_t idle = 0;
    };

    explicit OriginConnections(Limits limits);
    ~OriginConnections();
    OriginConnections(const OriginConnections&) = delete;
    OriginConnections& operator=(const OriginConnections&) = delete;

    // A connection to `origin` that is open and has nothing to read, the one
    // left last. `allowed` is asked for its address; one that it refuses is
    // closed. Nothing when there is none: the caller opens one.
    std::optional<Connection> take(const std::string& origin, const std::function<bool(std::string_view)>& allowed);
    // Keeps the connection for a later request, or closes it when a limit is
    // reached. Its last exchange is over.
    void leave(const std::string& origin, Connection connection);
    // A connection that take() gave had been closed by its origin.
    void note_retry();
    Counts counts() const;

private:
    struct Idle {
        Connection connection;
        Clock::time_point since;
    };
    void expire();

    const Limits limits_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::map<std::string, std::vector<Idle>> idle_; // Each in the order they were left.
    std::size_t count_ = 0;
    std::uint64_t reused_ = 0, opened_ = 0, retried_ = 0;
    bool stopping_ = false;
    std::thread expirer_; // Closes what stays idle, also when no request comes.
};

} // namespace neura::nvm
