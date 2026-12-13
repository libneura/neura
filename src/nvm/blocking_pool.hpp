#pragma once

#include "host.hpp"

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>

namespace neura::nvm {

// One separately provisioned pool per blocking work class (e.g. DNS/file).
// Native-only; not for use across fork. No worker calls into an Execution,
// a provider instance, or an embedding loop. A job gets a detached value and
// is a function pointer (no VM or provider capture). Its code must not access
// VM state indirectly, block on another pool job, or reenter this pool.
class BlockingPool {
    struct Job;
    struct Queue;

public:
    using Clock = std::chrono::steady_clock;
    using Work = HostCompletion (*)(HostValue);
    enum class Admission { Accepted, Full, Stopped, Expired, Invalid };
    enum class Outcome { Completed, Cancelled, Expired, Stopped, WorkerFailure };
    struct Result {
        Outcome outcome;
        // Only Completed carries the provider's answer.
        std::optional<HostCompletion> answer;
    };

    class Ticket {
    public:
        // The driver can consume exactly one logical outcome. An answer
        // already published wins against a later cancellation. Waiting for
        // readiness alone does not expire a running OS operation: arrange a
        // deadline check separately (take/cancel also check the deadline).
        std::optional<Result> take() const;
        // Dropping a ticket does not cancel: callers must cancel explicitly
        // when they relinquish ownership during execution teardown.
        void cancel() const;
        bool physically_finished() const;
        ExternalWait wait_source() const;

    private:
        friend class BlockingPool;
        explicit Ticket(std::shared_ptr<Job> job) : job_(std::move(job)) {}
        std::shared_ptr<Job> job_;
    };

    struct Submission {
        Admission status;
        std::optional<Ticket> ticket;
    };

    // Both limits must be positive. Queue capacity is separate from the
    // worker count. This is a count bound; caller must enforce byte budgets
    // for input and output values. A Ticket may outlive the pool. Queued
    // cancellations occupy a slot until dequeued.
    BlockingPool(std::size_t workers, std::size_t queue_capacity);
    ~BlockingPool();
    BlockingPool(const BlockingPool&) = delete;
    BlockingPool& operator=(const BlockingPool&) = delete;

    // Ownership check for post-fork embedding configuration. This does
    // not authorize using or destroying an inherited pool in the child.
    bool belongs_to_current_process() const noexcept;

    Submission submit(Work work, HostValue input, std::optional<Clock::time_point> deadline = std::nullopt);

    // Close admission, discard queued jobs, and wait for running calls to
    // return. No forceful interruption or detached threads. Safe to call
    // concurrently, but never from a job. Native calls that may hang need
    // their own OS deadline or process isolation.
    void shutdown();

private:
    void run();

    std::unique_ptr<Queue> queue_;
};

} // namespace neura::nvm
