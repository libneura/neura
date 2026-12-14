#pragma once

#include "nvm/blocking_pool.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace neura::server::private_lookup {

// Host-only prototype. No guest binding, worker protocol or listener.
inline constexpr std::size_t catalog_limit = 64 * 1024;

struct Route {
    std::uint64_t process, generation, task, scope, sequence;
    unsigned slot;
    bool operator==(const Route&) const = default;
};

enum class Admission { Accepted, Invalid, Busy, Expired, Closed };
enum class Miss : std::uint64_t { NotFound = 1, Rejected = 2 };

// Fixed statement on a private detached copy of an already pinned catalog.
// No file/URL/SQL authority or VM reference enters the job.
nvm::HostCompletion read_catalog(nvm::HostValue input);

class Owner {
public:
    using Pool = nvm::BlockingPool;
    using Clock = Pool::Clock;

    Owner(std::uint64_t process, std::string bytes, std::string_view approved_sha256);
    Admission submit(Route, std::uint64_t key, Clock::time_point deadline);
    bool cancel(Route);
    std::optional<nvm::HostCompletion> take(Route);
    void close();
    std::uint64_t generation() const noexcept { return process_; }
    bool physical_debt() {
        require_owner();
        retire();
        return job_ && !job_->ticket.physically_finished();
    }
    bool occupied(); // Logical completion and detached physical debt are distinct.

private:
    friend class OwnerProbe; // A native fixture may hold its actual query before publishing.
    Owner(std::uint64_t process, std::string bytes, std::string_view pin, Pool::Work);

    struct Owned {
        Route route;
        Clock::time_point deadline;
        Pool::Ticket ticket;
        bool revoked = false;
    };

    void require_owner() const;
    void retire();
    bool current(Route route) const { return job_ && job_->route == route && !job_->revoked; }

    const std::thread::id thread_ = std::this_thread::get_id();
    const std::uint64_t process_;
    const std::string bytes_;
    const Pool::Work work_;
    std::array<std::uint64_t, 2> consumed_{};
    bool closed_ = false;
    std::optional<Owned> job_;
    Pool pool_{1, 1}; // Outer slot permits one physical job total, not one per queue/worker.
};

} // namespace neura::server::private_lookup
