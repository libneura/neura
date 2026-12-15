#pragma once

#include "nvm/scheduler_config.hpp"
#include "nvm/task_slab.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace neura::nvm {

// Per-worker work-stealing deque combining an owner-affine LIFO slot with
// a FIFO/LIFO circular deque guarded cleanly at Level 6a of the lock order.
class alignas(64) WorkStealingDeque {
public:
    explicit WorkStealingDeque(std::size_t soft_capacity = 512)
        : soft_capacity_(std::max<std::size_t>(4, soft_capacity)) {}

    WorkStealingDeque(const WorkStealingDeque&) = delete;
    WorkStealingDeque& operator=(const WorkStealingDeque&) = delete;

    // Pushes `key` to the owner's side. If pushing overflows `soft_capacity_`,
    // up to half of the oldest entries are returned in `overflow_out` so the
    // caller can inject them into the global queue outside the deque lock.
    void push_back(TaskKey key, bool prefer_lifo, std::vector<TaskKey>& overflow_out) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (prefer_lifo) {
            if (lifo_slot_.has_value()) {
                ring_.push_back(*lifo_slot_);
            }
            lifo_slot_ = key;
        } else {
            ring_.push_back(key);
        }

        if (ring_.size() > soft_capacity_) {
            const std::size_t spill = std::max<std::size_t>(1, ring_.size() / 2);
            overflow_out.reserve(overflow_out.size() + spill);
            for (std::size_t i = 0; i < spill && !ring_.empty(); ++i) {
                overflow_out.push_back(ring_.front());
                ring_.pop_front();
            }
        }
    }

    // Pops from the owner's hot end (LIFO slot first, then ring back).
    std::optional<TaskKey> pop_back() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lifo_slot_.has_value()) {
            TaskKey k = *lifo_slot_;
            lifo_slot_.reset();
            return k;
        }
        if (ring_.empty()) {
            return std::nullopt;
        }
        TaskKey k = ring_.back();
        ring_.pop_back();
        return k;
    }

    // Steals the oldest work item from the thief side (ring front first, or
    // orphaned LIFO slot if ring is empty so no work is ever stranded).
    std::optional<TaskKey> steal_front() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ring_.empty()) {
            TaskKey k = ring_.front();
            ring_.pop_front();
            return k;
        }
        if (lifo_slot_.has_value()) {
            TaskKey k = *lifo_slot_;
            lifo_slot_.reset();
            return k;
        }
        return std::nullopt;
    }

    // Steals up to `max_count` oldest items (FIFO order in `out`).
    std::size_t steal_batch(std::size_t max_count, std::vector<TaskKey>& out) {
        if (max_count == 0) {
            return 0;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        std::size_t stolen = 0;
        while (stolen < max_count && !ring_.empty()) {
            out.push_back(ring_.front());
            ring_.pop_front();
            ++stolen;
        }
        if (stolen == 0 && lifo_slot_.has_value()) {
            out.push_back(*lifo_slot_);
            lifo_slot_.reset();
            ++stolen;
        }
        return stolen;
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return ring_.size() + (lifo_slot_.has_value() ? 1 : 0);
    }

    bool empty() const {
        return size() == 0;
    }

private:
    std::size_t soft_capacity_ = 512;
    mutable std::mutex mutex_;
    std::optional<TaskKey> lifo_slot_;
    std::deque<TaskKey> ring_;
};

// Bounded/anti-starvation locality-aware multi-worker scheduling pool.
// Lock ordering within pool: worker deque -> global_mutex_ -> park_mutex_.
class WorkStealingPool {
public:
    enum class PopSource {
        Local,
        Global,
        Stolen,
        None,
    };

    struct PopResult {
        std::optional<TaskKey> key;
        PopSource source = PopSource::None;
    };

    explicit WorkStealingPool(std::size_t workers,
                              const ParallelSchedulerConfig& config = {},
                              SchedulerMetrics* metrics = nullptr)
        : worker_count_(std::max<std::size_t>(1, workers)),
          config_(config.normalized()),
          metrics_(metrics) {
        deques_.reserve(worker_count_);
        for (std::size_t i = 0; i < worker_count_; ++i) {
            deques_.push_back(std::make_unique<WorkStealingDeque>(config_.local_deque_capacity));
        }
    }

    WorkStealingPool(const WorkStealingPool&) = delete;
    WorkStealingPool& operator=(const WorkStealingPool&) = delete;

    std::size_t worker_count() const noexcept { return worker_count_; }

    std::uint64_t current_epoch() const noexcept {
        return work_epoch_.load(std::memory_order_seq_cst);
    }

    void push_local(std::size_t worker_id, TaskKey key, bool prefer_lifo = true) {
        if (!key.valid()) {
            return;
        }
        if (worker_id >= worker_count_) {
            push_global(key);
            return;
        }

        std::vector<TaskKey> overflow;
        deques_[worker_id]->push_back(key, prefer_lifo, overflow);
        approx_queued_.fetch_add(1, std::memory_order_relaxed);

        if (!overflow.empty()) {
            {
                std::lock_guard<std::mutex> lock(global_mutex_);
                for (const TaskKey& ov : overflow) {
                    global_queue_.push_back(ov);
                }
            }
            // Note: overflow items were already counted in approx_queued_ when pushed locally.
        }
        signal_work_available();
    }

    void push_global(TaskKey key) {
        if (!key.valid()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(global_mutex_);
            global_queue_.push_back(key);
        }
        approx_queued_.fetch_add(1, std::memory_order_relaxed);
        signal_work_available();
    }

    void push_global_batch(std::span<const TaskKey> keys) {
        std::size_t pushed = 0;
        {
            std::lock_guard<std::mutex> lock(global_mutex_);
            for (const TaskKey& k : keys) {
                if (k.valid()) {
                    global_queue_.push_back(k);
                    ++pushed;
                }
            }
        }
        if (pushed > 0) {
            approx_queued_.fetch_add(pushed, std::memory_order_relaxed);
            wake_many(pushed);
        }
    }

    PopResult try_pop(std::size_t worker_id,
                      std::uint64_t& rng_state,
                      std::uint32_t& local_pop_streak) {
        if (worker_id >= worker_count_) {
            if (auto g = pop_global_one()) {
                return PopResult{g, PopSource::Global};
            }
            return {};
        }

        // Anti-starvation: periodically check global injection queue before local LIFO.
        if (local_pop_streak >= config_.global_poll_interval) {
            local_pop_streak = 0;
            if (auto g = pop_global_batch(worker_id)) {
                record_global_pop(worker_id);
                return PopResult{g, PopSource::Global};
            }
        }

        if (auto local = deques_[worker_id]->pop_back()) {
            ++local_pop_streak;
            record_local_pop(worker_id);
            approx_queued_.fetch_sub(1, std::memory_order_relaxed);
            return PopResult{local, PopSource::Local};
        }

        local_pop_streak = 0;
        if (auto g = pop_global_batch(worker_id)) {
            record_global_pop(worker_id);
            return PopResult{g, PopSource::Global};
        }

        if (config_.enable_work_stealing && worker_count_ > 1) {
            if (auto stolen = steal_from_victim(worker_id, rng_state)) {
                approx_queued_.fetch_sub(1, std::memory_order_relaxed);
                return PopResult{stolen, PopSource::Stolen};
            }
        }

        return {};
    }

    // Parks the calling worker safely without lost wakeups using seq_cst epoch
    // + sleeping counter Dekker handshake. Returns false when pool is stopping.
    bool wait_for_work(std::size_t worker_id, std::uint64_t seen_epoch) {
        if (stopped_.load(std::memory_order_acquire)) {
            return false;
        }
        std::unique_lock<std::mutex> lock(park_mutex_);
        if (stopped_.load(std::memory_order_acquire)) {
            return false;
        }

        sleeping_workers_.fetch_add(1, std::memory_order_seq_cst);
        if (work_epoch_.load(std::memory_order_seq_cst) != seen_epoch ||
            stopped_.load(std::memory_order_acquire)) {
            sleeping_workers_.fetch_sub(1, std::memory_order_seq_cst);
            return !stopped_.load(std::memory_order_acquire);
        }

        if (metrics_ && worker_id < worker_count_) {
            metrics_->worker(worker_id).worker_parks.fetch_add(1, std::memory_order_relaxed);
        }

        const std::uint64_t target_epoch = seen_epoch;
        park_cv_.wait(lock, [&] {
            return stopped_.load(std::memory_order_acquire) ||
                   work_epoch_.load(std::memory_order_acquire) != target_epoch;
        });

        sleeping_workers_.fetch_sub(1, std::memory_order_seq_cst);
        if (metrics_ && worker_id < worker_count_) {
            metrics_->worker(worker_id).worker_wakes.fetch_add(1, std::memory_order_relaxed);
        }
        return !stopped_.load(std::memory_order_acquire);
    }

    void wake_one_idle() {
        signal_work_available();
    }

    void wake_all() {
        work_epoch_.fetch_add(1, std::memory_order_seq_cst);
        std::lock_guard<std::mutex> lock(park_mutex_);
        park_cv_.notify_all();
    }

    void stop() {
        stopped_.store(true, std::memory_order_release);
        work_epoch_.fetch_add(1, std::memory_order_seq_cst);
        std::lock_guard<std::mutex> lock(park_mutex_);
        park_cv_.notify_all();
    }

    bool stopped() const noexcept {
        return stopped_.load(std::memory_order_acquire);
    }

    std::size_t sleeping_count() const noexcept {
        return sleeping_workers_.load(std::memory_order_relaxed);
    }

    std::size_t approx_queued() const noexcept {
        return approx_queued_.load(std::memory_order_relaxed);
    }

    std::size_t global_size() const {
        std::lock_guard<std::mutex> lock(global_mutex_);
        return global_queue_.size();
    }

    static std::uint64_t next_rng(std::uint64_t& state) noexcept {
        if (state == 0) {
            state = 0x9E3779B97F4A7C15ULL;
        }
        state ^= state >> 12U;
        state ^= state << 25U;
        state ^= state >> 27U;
        return state * 0x2545F4914F6CDD1DULL;
    }

private:
    void signal_work_available() {
        work_epoch_.fetch_add(1, std::memory_order_seq_cst);
        if (sleeping_workers_.load(std::memory_order_seq_cst) > 0) {
            std::lock_guard<std::mutex> lock(park_mutex_);
            park_cv_.notify_one();
        }
    }

    void wake_many(std::size_t count) {
        work_epoch_.fetch_add(1, std::memory_order_seq_cst);
        const std::size_t sleeping = sleeping_workers_.load(std::memory_order_seq_cst);
        if (sleeping > 0) {
            std::lock_guard<std::mutex> lock(park_mutex_);
            if (count >= sleeping || count >= worker_count_) {
                park_cv_.notify_all();
            } else {
                for (std::size_t i = 0; i < count; ++i) {
                    park_cv_.notify_one();
                }
            }
        }
    }

    std::optional<TaskKey> pop_global_one() {
        std::lock_guard<std::mutex> lock(global_mutex_);
        if (global_queue_.empty()) {
            return std::nullopt;
        }
        TaskKey k = global_queue_.front();
        global_queue_.pop_front();
        approx_queued_.fetch_sub(1, std::memory_order_relaxed);
        return k;
    }

    // Pops up to min(global/N + 1, 8) items; returns the first directly and
    // transfers remaining stolen batch into the worker's local deque.
    std::optional<TaskKey> pop_global_batch(std::size_t worker_id) {
        std::vector<TaskKey> batch;
        {
            std::lock_guard<std::mutex> lock(global_mutex_);
            if (global_queue_.empty()) {
                return std::nullopt;
            }
            const std::size_t want = std::min<std::size_t>(
                global_queue_.size(),
                std::min<std::size_t>(8, global_queue_.size() / worker_count_ + 1));
            batch.reserve(want);
            for (std::size_t i = 0; i < want; ++i) {
                batch.push_back(global_queue_.front());
                global_queue_.pop_front();
            }
        }

        if (batch.empty()) {
            return std::nullopt;
        }
        // Only the directly returned item leaves the pool; any remaining items stay queued locally.
        approx_queued_.fetch_sub(1, std::memory_order_relaxed);

        if (batch.size() > 1) {
            std::vector<TaskKey> overflow;
            for (std::size_t i = batch.size() - 1; i >= 1; --i) {
                deques_[worker_id]->push_back(batch[i], false, overflow);
            }
            if (!overflow.empty()) {
                std::lock_guard<std::mutex> lock(global_mutex_);
                for (const TaskKey& ov : overflow) {
                    global_queue_.push_back(ov);
                }
            }
        }
        return batch.front();
    }

    std::optional<TaskKey> steal_from_victim(std::size_t self_id, std::uint64_t& rng_state) {
        const std::size_t start =
            static_cast<std::size_t>(next_rng(rng_state) % (worker_count_ - 1));
        for (std::size_t offset = 0; offset < worker_count_ - 1; ++offset) {
            std::size_t victim = (self_id + 1 + ((start + offset) % (worker_count_ - 1))) % worker_count_;
            if (metrics_) {
                metrics_->worker(self_id).steals_attempted.fetch_add(1, std::memory_order_relaxed);
            }
            if (auto k = deques_[victim]->steal_front()) {
                if (metrics_) {
                    metrics_->worker(self_id).steals_succeeded.fetch_add(1, std::memory_order_relaxed);
                }
                return k;
            }
        }
        return std::nullopt;
    }

    void record_local_pop(std::size_t worker_id) const noexcept {
        if (metrics_ && worker_id < worker_count_) {
            metrics_->worker(worker_id).local_pops.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void record_global_pop(std::size_t worker_id) const noexcept {
        if (metrics_ && worker_id < worker_count_) {
            metrics_->worker(worker_id).global_pops.fetch_add(1, std::memory_order_relaxed);
        }
    }

    std::size_t worker_count_ = 1;
    ParallelSchedulerConfig config_;
    SchedulerMetrics* metrics_ = nullptr;

    std::vector<std::unique_ptr<WorkStealingDeque>> deques_;
    mutable std::mutex global_mutex_;
    std::deque<TaskKey> global_queue_;

    alignas(64) std::atomic<std::uint64_t> work_epoch_{1};
    alignas(64) std::atomic<std::size_t> sleeping_workers_{0};
    alignas(64) std::atomic<std::size_t> approx_queued_{0};
    std::atomic<bool> stopped_{false};
    std::mutex park_mutex_;
    std::condition_variable park_cv_;
};

} // namespace neura::nvm
