#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>
#include <vector>

namespace neura::nvm {

// issued_ includes the unspent balance of each worker. A worker normally
// spends from its own cache line. At the hard limit, reclaim every unused
// credit before refusing a charge, even from workers blocked in a provider.
class BatchedStepBudget {
public:
    struct Snapshot {
        std::uint64_t hard_limit, consumed, reserved;
    };

    explicit BatchedStepBudget(std::uint64_t limit = 0) : limit_(limit ? limit : UINT64_MAX) {}

    Snapshot snapshot() const {
        std::lock_guard lock(mutex_);
        std::uint64_t reserved = 0;
        for (auto* credit : credits_) reserved += credit->load(std::memory_order_relaxed);
        return {limit_, issued_ - reserved, reserved};
    }
    std::uint64_t consumed_approx() const { return snapshot().consumed; }

private:
    friend class LocalStepSlice;
    const std::uint64_t limit_;
    std::uint64_t issued_ = 0;
    mutable std::mutex mutex_;
    std::vector<std::atomic<std::uint64_t>*> credits_;
};

class alignas(64) LocalStepSlice {
public:
    LocalStepSlice(BatchedStepBudget& budget, std::uint64_t quantum)
        : budget_(budget), quantum_(std::max<std::uint64_t>(1, quantum)) {
        std::lock_guard lock(budget_.mutex_);
        budget_.credits_.push_back(&credit_);
    }
    ~LocalStepSlice() {
        std::lock_guard lock(budget_.mutex_);
        budget_.issued_ -= credit_.exchange(0);
        std::erase(budget_.credits_, &credit_);
    }
    bool consume_one() { return consume(1); }
    bool consume(std::uint64_t count) {
        auto available = credit_.load(std::memory_order_relaxed);
        while (available >= count) {
            if (credit_.compare_exchange_weak(available, available - count, std::memory_order_relaxed)) return true;
        }
        std::lock_guard lock(budget_.mutex_);
        auto& issued = budget_.issued_;
        issued -= credit_.exchange(0, std::memory_order_relaxed);
        if (count > budget_.limit_ - issued) {
            for (auto* balance : budget_.credits_) issued -= balance->exchange(0, std::memory_order_relaxed);
            if (count > budget_.limit_ - issued) return false;
        }
        const auto grant = std::min(budget_.limit_ - issued, std::max(count, quantum_));
        issued += grant;
        credit_.store(grant - count, std::memory_order_relaxed);
        return true;
    }
    void flush() {
        std::lock_guard lock(budget_.mutex_);
        budget_.issued_ -= credit_.exchange(0, std::memory_order_relaxed);
    }

private:
    BatchedStepBudget& budget_;
    std::uint64_t quantum_;
    std::atomic<std::uint64_t> credit_{0};
};

} // namespace neura::nvm
