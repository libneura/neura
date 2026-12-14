#pragma once

#include "nvm/blocking_pool.hpp"
#include "nvm/resource_budget.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace neura::server { class ReviewedLookupHostLeg; }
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
    using PhysicalBudget = std::shared_ptr<const nvm::ResourceBudget>;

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
    // Borrowed/pinned descriptor for the owner reactor. Read it only with
    // take_physical_ready(); never use readiness as a logical result.
    nvm::ReactorWakeup::Watch physical_watch() const;
    std::optional<Route> take_physical_ready();

private:
    friend class OwnerProbe; // A native fixture may hold its actual query before publishing.
    friend class neura::server::ReviewedLookupHostLeg;
    // Set once by the host embedding before any first admission.
    void bind_physical_budget(PhysicalBudget);
    Owner(std::uint64_t process, std::string bytes, std::string_view pin, Pool::Work);

    struct Owned {
        Route route;
        Clock::time_point deadline;
        Pool::Ticket ticket;
        nvm::ReactorWakeup::Key physical;
        std::optional<nvm::ResourceBudget::Lease> capacity;
        bool revoked = false;
    };

    void require_owner() const;
    void retire();
    void release_finished();
    bool current(Route route) const { return job_ && job_->route == route && !job_->revoked; }

    const std::thread::id thread_ = std::this_thread::get_id();
    const std::uint64_t process_;
    const std::string bytes_;
    const Pool::Work work_;
    std::array<std::uint64_t, 2> consumed_{};
    bool closed_ = false;
    PhysicalBudget physical_budget_;
    // If exact retirement is noticed during failure/cancel instead of
    // reactor dispatch, keep its bounded audit receipt for the supervisor.
    std::optional<Route> closed_capacity_receipt_;
    std::optional<Owned> job_;
    // Pool is destroyed/joined before its one watch, even if an owner
    // discards the caller while a physical SQLite operation is still live.
    nvm::ReactorWakeup physical_{1};
    Pool pool_{1, 1}; // Outer slot permits one physical job total, not one per queue/worker.
};

} // namespace neura::server::private_lookup
