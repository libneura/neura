#pragma once

#ifdef __linux__

#include "server/worker_mux.hpp"

#include <fcntl.h>
#include <linux/magic.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>

namespace neura::server::worker {

// CLOCK_MONOTONIC is virtualized per Linux time namespace. We may use an
// absolute stamp only on a same-kernel, same-time-namespace local channel,
// from a supervisor that does not change namespaces while attached.
class MuxClock {
public:
    struct Identity {
        std::uint64_t device, inode;
        bool operator==(const Identity&) const = default;
    };

    static constexpr std::uint64_t maximum_nanos = 30'000'000'000;

    static std::optional<Identity> self() {
        return identity("/proc/self/ns/time");
    }

    static bool local_stream(int fd) {
        int type, family;
        socklen_t length = sizeof(type);
        if (::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) != 0 || type != SOCK_STREAM)
            return false;
        length = sizeof(family);
        if (::getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &family, &length) != 0 || family != AF_UNIX)
            return false;
        return true;
    }

    static std::optional<Identity> peer(int fd) {
        if (!local_stream(fd)) return std::nullopt;
        std::error_code error;
        const auto pid = platform::peer_pid(fd, error);
        if (!pid || *pid <= 0) return std::nullopt;
        return identity("/proc/" + std::to_string(*pid) + "/ns/time");
    }

    static std::optional<std::uint64_t> now() noexcept {
        timespec time{};
        constexpr std::uint64_t second = 1'000'000'000;
        if (::clock_gettime(CLOCK_MONOTONIC, &time) != 0 || time.tv_sec < 0 ||
            time.tv_nsec < 0 || time.tv_nsec >= static_cast<long>(second)) return std::nullopt;
        const auto subseconds = static_cast<std::uint64_t>(time.tv_nsec);
        const auto seconds = static_cast<std::uint64_t>(time.tv_sec);
        if (seconds > (INT64_MAX - subseconds) / second) return std::nullopt;
        return seconds * second + subseconds;
    }

    static bool supported(int fd, const MuxDeadline& deadline, std::uint64_t current) {
        const auto local = self();
        const auto remote = peer(fd);
        return !deadline.anchored() && local && remote == local && deadline.time_device == local->device && deadline.time_inode == local->inode &&
               deadline.bound_ns > 0 && deadline.bound_ns <= INT64_MAX &&
               (deadline.bound_ns <= current || deadline.bound_ns - current <= maximum_nanos);
    }

    static constexpr std::array<std::uint8_t, 4> anchor_magic{'M', 'C', 'L', '2'};
    static constexpr std::size_t anchor_count = 8;
    static constexpr std::size_t anchor_size = anchor_magic.size() + 8 * anchor_count;
    static constexpr std::uint64_t maximum_anchor_age_ns = 5'000'000'000;
    using Anchors = std::array<std::uint64_t, anchor_count>;

    static std::vector<std::uint8_t> encode_anchor(const Anchors& anchors) {
        std::vector<std::uint8_t> bytes(anchor_magic.begin(), anchor_magic.end());
        for (auto token : anchors) mux::append_le(bytes, token, 8);
        return bytes;
    }

    static std::optional<Anchors> decode_anchor(std::span<const std::uint8_t> bytes) {
        if (bytes.size() != anchor_size || !std::ranges::equal(bytes.first(anchor_magic.size()), anchor_magic))
            return std::nullopt;
        Anchors anchors{};
        for (std::size_t i = 0; i < anchors.size(); ++i) {
            anchors[i] = mux::read_le(bytes.subspan(anchor_magic.size() + i * 8, 8));
            if (!anchors[i] || std::find(anchors.begin(), anchors.begin() + i, anchors[i]) != anchors.begin() + i)
                return std::nullopt;
        }
        return anchors;
    }

    // Call only after receiving a fresh single-use token from the dedicated
    // worker. A delay between its sample and this read consumes budget.
    static std::optional<MuxDeadline> remaining(std::uint64_t token, std::uint64_t host_due) {
        const auto now_ns = now();
        if (!now_ns || !token || host_due <= *now_ns || host_due > INT64_MAX) return std::nullopt;
        const auto remaining = host_due - *now_ns;
        if (remaining > maximum_nanos) return std::nullopt;
        return MuxDeadline{remaining, MuxDeadline::anchor_device, token};
    }

    static std::optional<std::uint64_t> anchored_due(std::uint64_t anchor, std::uint64_t now_ns,
                                                       Anchors& tokens, const MuxDeadline& deadline) {
        if (!anchor || now_ns < anchor || now_ns - anchor > maximum_anchor_age_ns || anchor > INT64_MAX ||
            !deadline.anchored() || !deadline.time_inode || !deadline.bound_ns ||
            deadline.bound_ns > maximum_nanos || deadline.bound_ns > INT64_MAX - anchor) return std::nullopt;
        const auto token = std::find(tokens.begin(), tokens.end(), deadline.time_inode);
        if (token == tokens.end()) return std::nullopt;
        *token = 0;
        return anchor + deadline.bound_ns;
    }

private:
    static std::optional<Identity> identity(const std::string& path) {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return std::nullopt;
        struct stat fs{};
        struct statfs kind{};
        const bool good = ::fstat(fd, &fs) == 0 && ::fstatfs(fd, &kind) == 0 &&
                          kind.f_type == NSFS_MAGIC && fs.st_ino != 0;
        (void)::close(fd);
        if (!good) return std::nullopt;
        return Identity{static_cast<std::uint64_t>(fs.st_dev), static_cast<std::uint64_t>(fs.st_ino)};
    }
};

} // namespace neura::server::worker

#endif // __linux__
