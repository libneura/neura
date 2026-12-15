#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>

namespace neura::nvm {

// Thread-safe batched step accounting enforcing the global invariant:
//     consumed + total_reserved <= hard_limit   (whenever hard_limit > 0)
// Workers reserve small step quanta locally, run block transitions lock-free
// within their grant, and reconcile unused steps back on park/preempt/finish.
class BatchedStepBudget {
public:
    struct Grant {
        std::uint64_t steps = 0;
        bool limit_exhausted = false;
    };

    struct Snapshot {
        std::uint64_t hard_limit = 0;
        std::uint64_t consumed = 0;
        std::uint64_t reserved = 0;
    };

    explicit BatchedStepBudget(std::uint64_t hard_limit = 0, std::uint64_t default_quantum = 64) noexcept
        : hard_limit_(hard_limit),
          default_quantum_(std::max<std::uint64_t>(1, default_quantum)) {}

    BatchedStepBudget(const BatchedStepBudget&) = delete;
    BatchedStepBudget& operator=(const BatchedStepBudget&) = delete;

    std::uint64_t hard_limit() const noexcept { return hard_limit_; }
    std::uint64_t default_quantum() const noexcept { return default_quantum_; }

    Grant reserve(std::uint64_t desired = 0) noexcept {
        if (desired == 0) {
            desired = default_quantum_;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (hard_limit_ == 0) {
            total_reserved_ += desired;
            return Grant{desired, false};
        }
        const std::uint64_t committed = consumed_ + total_reserved_;
        if (committed >= hard_limit_) {
            return Grant{0, true};
        }
        const std::uint64_t available = hard_limit_ - committed;
        const std::uint64_t grant = std::min(desired, available);
        total_reserved_ += grant;
        return Grant{grant, false};
    }

    // Settles `spent` executed steps and `unspent` leftover steps from a prior Grant.
    void settle(std::uint64_t spent, std::uint64_t unspent) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        consumed_ += spent;
        consumed_relaxed_.store(consumed_, std::memory_order_relaxed);
        const std::uint64_t total_settled = spent + unspent;
        if (total_settled <= total_reserved_) {
            total_reserved_ -= total_settled;
        } else {
            total_reserved_ = 0;
        }
    }

    // Atomically settles the previous slice and reserves the next slice.
    Grant settle_and_reserve(std::uint64_t spent,
                             std::uint64_t unspent,
                             std::uint64_t next_desired = 0) noexcept {
        if (next_desired == 0) {
            next_desired = default_quantum_;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        consumed_ += spent;
        consumed_relaxed_.store(consumed_, std::memory_order_relaxed);
        const std::uint64_t total_settled = spent + unspent;
        if (total_settled <= total_reserved_) {
            total_reserved_ -= total_settled;
        } else {
            total_reserved_ = 0;
        }

        if (hard_limit_ == 0) {
            total_reserved_ += next_desired;
            return Grant{next_desired, false};
        }
        const std::uint64_t committed = consumed_ + total_reserved_;
        if (committed >= hard_limit_) {
            return Grant{0, true};
        }
        const std::uint64_t available = hard_limit_ - committed;
        const std::uint64_t grant = std::min(next_desired, available);
        total_reserved_ += grant;
        return Grant{grant, false};
    }

    // Direct 1-step charge when executing outside a worker batch (e.g. coordinator/init).
    bool try_consume_direct(std::uint64_t count = 1) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (hard_limit_ > 0 && consumed_ + total_reserved_ + count > hard_limit_) {
            return false;
        }
        consumed_ += count;
        consumed_relaxed_.store(consumed_, std::memory_order_relaxed);
        return true;
    }

    std::uint64_t consumed_approx() const noexcept {
        return consumed_relaxed_.load(std::memory_order_relaxed);
    }

    Snapshot snapshot() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return Snapshot{hard_limit_, consumed_, total_reserved_};
    }

private:
    std::uint64_t hard_limit_ = 0;
    std::uint64_t default_quantum_ = 64;
    mutable std::mutex mutex_;
    std::uint64_t consumed_ = 0;
    std::uint64_t total_reserved_ = 0;
    std::atomic<std::uint64_t> consumed_relaxed_{0};
};

// Worker-local slice helper wrapping reserve/consume/flush against BatchedStepBudget.
class LocalStepSlice {
public:
    LocalStepSlice(BatchedStepBudget& budget, std::uint64_t quantum) noexcept
        : budget_(budget), quantum_(std::max<std::uint64_t>(1, quantum)) {}

    ~LocalStepSlice() {
        flush();
    }

    LocalStepSlice(const LocalStepSlice&) = delete;
    LocalStepSlice& operator=(const LocalStepSlice&) = delete;

    // Attempts to consume `count` steps, capped by `tighter_cap` if non-zero.
    // Returns false when global hard limit is reached.
    bool consume_one() noexcept {
        if (remaining_ == 0) {
            auto grant = budget_.settle_and_reserve(spent_, 0, quantum_);
            spent_ = 0;
            remaining_ = grant.steps;
            if (grant.limit_exhausted || remaining_ == 0) {
                return false;
            }
        }
        --remaining_;
        ++spent_;
        return true;
    }

    std::uint64_t remaining() const noexcept { return remaining_; }
    std::uint64_t pending_spent() const noexcept { return spent_; }

    void flush() noexcept {
        if (spent_ > 0 || remaining_ > 0) {
            budget_.settle(spent_, remaining_);
            spent_ = 0;
            remaining_ = 0;
        }
    }

private:
    BatchedStepBudget& budget_;
    std::uint64_t quantum_ = 64;
    std::uint64_t remaining_ = 0;
    std::uint64_t spent_ = 0;
};

} // namespace neura::nvm
