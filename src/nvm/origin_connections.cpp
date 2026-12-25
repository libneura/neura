#include "origin_connections.hpp"

#include <algorithm>
#include <cerrno>
#include <utility>

#include <sys/socket.h>
#include <unistd.h>

namespace neura::nvm {
namespace {
// Open, and nothing has arrived: a byte now would belong to no request.
bool quiet(int descriptor) {
    char byte;
    for (;;) {
        if (::recv(descriptor, &byte, 1, MSG_PEEK | MSG_DONTWAIT) >= 0) return false;
        if (errno != EINTR) return errno == EAGAIN || errno == EWOULDBLOCK;
    }
}
} // namespace

OriginConnections::OriginConnections(Limits limits) : limits_(limits), expirer_([this] { expire(); }) {}

OriginConnections::~OriginConnections() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_one();
    expirer_.join();
    for (auto& [origin, kept] : idle_)
        for (auto& idle : kept) ::close(idle.connection.descriptor);
}

std::optional<OriginConnections::Connection> OriginConnections::take(
    const std::string& origin, const std::function<bool(std::string_view)>& allowed) {
    for (;;) {
        Connection connection;
        {
            std::lock_guard lock(mutex_);
            const auto at = idle_.find(origin);
            if (at == idle_.end()) {
                ++opened_;
                return std::nullopt;
            }
            const auto now = Clock::now();
            auto& last = at->second.back();
            const bool old = now - last.since >= limits_.idle_time || now - last.connection.opened >= limits_.age;
            connection = std::move(last.connection);
            at->second.pop_back();
            --count_;
            if (at->second.empty()) idle_.erase(at);
            if (old) {
                ::close(connection.descriptor);
                continue;
            }
        }
        // Without the lock: these are system calls and the caller's code.
        if ((!allowed || allowed(connection.address)) && quiet(connection.descriptor)) {
            std::lock_guard lock(mutex_);
            ++reused_;
            return connection;
        }
        ::close(connection.descriptor);
    }
}

void OriginConnections::leave(const std::string& origin, Connection connection) {
    ++connection.exchanges;
    const int descriptor = connection.descriptor;
    try {
        const auto now = Clock::now();
        bool first = false;
        {
            std::lock_guard lock(mutex_);
            if (count_ < limits_.idle && connection.exchanges < limits_.exchanges &&
                now - connection.opened < limits_.age) {
                idle_[origin].push_back({std::move(connection), now});
                first = count_++ == 0;
                if (!first) return;
            }
        }
        if (first) {
            changed_.notify_one();
            return;
        }
    } catch (...) { // No memory to keep it.
        std::lock_guard lock(mutex_);
        const auto at = idle_.find(origin);
        if (at != idle_.end() && at->second.empty()) idle_.erase(at);
    }
    ::close(descriptor);
}

void OriginConnections::note_retry() {
    std::lock_guard lock(mutex_);
    ++retried_;
    ++opened_;
}

OriginConnections::Counts OriginConnections::counts() const {
    std::lock_guard lock(mutex_);
    return {reused_, opened_, retried_, count_};
}

void OriginConnections::expire() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        if (count_ == 0) {
            changed_.wait(lock);
            continue;
        }
        // The next look is when the oldest one ends. A later one ends later.
        const auto now = Clock::now();
        auto next = Clock::time_point::max();
        for (auto at = idle_.begin(); at != idle_.end();) {
            auto& kept = at->second;
            const auto end = std::ranges::find_if(kept, [&](const Idle& idle) { return now - idle.since < limits_.idle_time; });
            for (auto idle = kept.begin(); idle != end; ++idle) ::close(idle->connection.descriptor);
            count_ -= static_cast<std::size_t>(end - kept.begin());
            kept.erase(kept.begin(), end);
            if (kept.empty()) {
                at = idle_.erase(at);
                continue;
            }
            next = std::min(next, kept.front().since + std::chrono::duration_cast<Clock::duration>(limits_.idle_time));
            ++at;
        }
        // Not for each one that is left: at most every tenth of the time.
        if (count_ != 0)
            changed_.wait_until(lock, std::max(next, now + std::chrono::duration_cast<Clock::duration>(limits_.idle_time / 10)),
                                [this] { return stopping_; });
    }
}

} // namespace neura::nvm
