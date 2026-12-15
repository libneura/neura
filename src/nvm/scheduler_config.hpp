#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace neura::nvm {

enum class SchedulerMode {
    Reference,
    Parallel,
    Auto,
};

enum class TraceRecordingPolicy {
    Full,
    Redacted,
    MetadataOnly,
};

enum class TraceOverflowPolicy {
    FailRun,
    DropOptional,
    Truncate,
};

struct ParallelSchedulerConfig {
    // 0 means auto-detect from CPU affinity + cgroup quota.
    std::size_t workers = 0;
    // Reclaimable credits, independent of the task's scheduling quantum.
    std::size_t worker_step_quantum = 16384;
    std::size_t global_queue_capacity = 4096;
    std::size_t local_deque_capacity = 512;
    std::uint32_t global_poll_interval = 31;
    bool enable_work_stealing = true;
    bool enable_tier1 = true;

    // Garbage collection and RegionTracker parameters.
    std::size_t gc_soft_eviction_trigger_pct = 85;
    std::size_t gc_min_trigger_cells = 4096;
    std::size_t gc_growth_factor = 2;

    // Host coordinator command queue bound.
    std::size_t max_in_flight_host_commands = 1024;

    // Trace v5 configuration.
    std::uint64_t trace_max_bytes = 256ULL * 1024ULL * 1024ULL;
    std::size_t trace_chunk_events = 2048;
    TraceRecordingPolicy trace_policy = TraceRecordingPolicy::Full;
    TraceOverflowPolicy trace_overflow = TraceOverflowPolicy::FailRun;
    std::uint64_t trace_seed = 0;

    // Clamps tuning parameters into valid operational ranges without mutating policy flags.
    ParallelSchedulerConfig normalized() const noexcept;
};

std::string_view to_string(SchedulerMode mode) noexcept;
std::string_view to_string(TraceRecordingPolicy policy) noexcept;
std::string_view to_string(TraceOverflowPolicy policy) noexcept;

std::optional<SchedulerMode> parse_scheduler_mode(std::string_view text) noexcept;
std::optional<TraceRecordingPolicy> parse_trace_recording_policy(std::string_view text) noexcept;
std::optional<TraceOverflowPolicy> parse_trace_overflow_policy(std::string_view text) noexcept;

// Detects effective usable CPU parallelism from process affinity mask,
// Linux cgroup v2/v1 CPU quotas, and hardware concurrency (always >= 1).
std::size_t detect_effective_worker_count() noexcept;

// Resolves explicit worker count override or auto-detection fallback.
std::size_t resolve_worker_count(const ParallelSchedulerConfig& config) noexcept;

// Parsing helpers exposed for deterministic unit testing of Linux cgroup files.
std::optional<std::size_t> parse_cgroup_v2_cpu_max(std::string_view content) noexcept;
std::optional<std::size_t> parse_cpuset_cpu_count(std::string_view content) noexcept;

struct SchedulerMetricsSnapshot {
    std::size_t configured_workers = 0;
    std::size_t active_workers = 0;
    std::size_t runnable_tasks_approx = 0;
    std::size_t live_tasks = 0;
    std::size_t parked_tasks = 0;

    std::uint64_t tasks_spawned = 0;
    std::uint64_t tasks_completed = 0;
    std::uint64_t tasks_cancelled = 0;
    std::uint64_t tasks_faulted = 0;
    std::uint64_t tasks_dispatched = 0;
    std::uint64_t steps_executed = 0;

    std::uint64_t local_pops = 0;
    std::uint64_t global_pops = 0;
    std::uint64_t steals_attempted = 0;
    std::uint64_t steals_succeeded = 0;
    std::uint64_t worker_parks = 0;
    std::uint64_t worker_wakes = 0;

    std::uint64_t channels_created = 0;
    std::uint64_t channel_messages = 0;
    std::uint64_t selects_executed = 0;
    std::uint64_t timers_fired = 0;
    std::uint64_t guards_acquired = 0;
    std::uint64_t guards_migrated = 0;
    std::uint64_t host_requests_submitted = 0;
    std::uint64_t host_requests_completed = 0;
    std::uint64_t parallel_map_batches = 0;

    std::uint64_t gc_collections = 0;
    std::uint64_t gc_cells_reclaimed = 0;
    std::uint64_t gc_soft_cells_evicted = 0;
    std::uint64_t gc_total_pause_ns = 0;
    std::uint64_t gc_max_pause_ns = 0;
    std::uint64_t region_private_allocs = 0;
    std::uint64_t region_publications = 0;
    std::uint64_t region_bulk_reclaimed = 0;

    std::uint64_t trace_events_recorded = 0;
    std::uint64_t trace_bytes_recorded = 0;
    std::uint64_t trace_dropped_events = 0;
};

class SchedulerMetrics {
public:
    explicit SchedulerMetrics(std::size_t workers = 1);

    SchedulerMetrics(const SchedulerMetrics&) = delete;
    SchedulerMetrics& operator=(const SchedulerMetrics&) = delete;

    struct alignas(64) WorkerCounters {
        std::atomic<std::uint64_t> tasks_dispatched{0};
        std::atomic<std::uint64_t> steps_executed{0};
        std::atomic<std::uint64_t> local_pops{0};
        std::atomic<std::uint64_t> global_pops{0};
        std::atomic<std::uint64_t> steals_attempted{0};
        std::atomic<std::uint64_t> steals_succeeded{0};
        std::atomic<std::uint64_t> worker_parks{0};
        std::atomic<std::uint64_t> worker_wakes{0};
    };

    WorkerCounters& worker(std::size_t index) noexcept {
        return workers_[index < workers_.size() ? index : 0];
    }

    const WorkerCounters& worker(std::size_t index) const noexcept {
        return workers_[index < workers_.size() ? index : 0];
    }

    template <typename T>
    struct alignas(64) PaddedAtomic {
        std::atomic<T> value{0};
    };

    void set_active_workers(std::size_t count) noexcept {
        active_workers_.value.store(count, std::memory_order_relaxed);
    }
    void set_runnable_tasks_approx(std::size_t count) noexcept {
        runnable_tasks_approx_.value.store(count, std::memory_order_relaxed);
    }
    void set_live_tasks(std::size_t count) noexcept {
        live_tasks_.value.store(count, std::memory_order_relaxed);
    }
    void set_parked_tasks(std::size_t count) noexcept {
        parked_tasks_.value.store(count, std::memory_order_relaxed);
    }

    void add_live_tasks(std::int64_t delta) noexcept {
        if (delta >= 0) {
            live_tasks_.value.fetch_add(static_cast<std::size_t>(delta), std::memory_order_relaxed);
        } else {
            live_tasks_.value.fetch_sub(static_cast<std::size_t>(-delta), std::memory_order_relaxed);
        }
    }
    void add_parked_tasks(std::int64_t delta) noexcept {
        if (delta >= 0) {
            parked_tasks_.value.fetch_add(static_cast<std::size_t>(delta), std::memory_order_relaxed);
        } else {
            parked_tasks_.value.fetch_sub(static_cast<std::size_t>(-delta), std::memory_order_relaxed);
        }
    }

    void inc_tasks_spawned(std::uint64_t n = 1) noexcept {
        tasks_spawned_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_tasks_completed(std::uint64_t n = 1) noexcept {
        tasks_completed_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_tasks_cancelled(std::uint64_t n = 1) noexcept {
        tasks_cancelled_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_tasks_faulted(std::uint64_t n = 1) noexcept {
        tasks_faulted_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_channels_created(std::uint64_t n = 1) noexcept {
        channels_created_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_channel_messages(std::uint64_t n = 1) noexcept {
        channel_messages_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_selects_executed(std::uint64_t n = 1) noexcept {
        selects_executed_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_timers_fired(std::uint64_t n = 1) noexcept {
        timers_fired_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_guards_acquired(std::uint64_t n = 1) noexcept {
        guards_acquired_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_guards_migrated(std::uint64_t n = 1) noexcept {
        guards_migrated_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_host_requests_submitted(std::uint64_t n = 1) noexcept {
        host_requests_submitted_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_host_requests_completed(std::uint64_t n = 1) noexcept {
        host_requests_completed_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_parallel_map_batches(std::uint64_t n = 1) noexcept {
        parallel_map_batches_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void record_gc(std::uint64_t pause_ns, std::uint64_t reclaimed_cells, std::uint64_t evicted_soft) noexcept;
    void inc_region_private_allocs(std::uint64_t n = 1) noexcept {
        region_private_allocs_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_region_publications(std::uint64_t n = 1) noexcept {
        region_publications_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_region_bulk_reclaimed(std::uint64_t n = 1) noexcept {
        region_bulk_reclaimed_.value.fetch_add(n, std::memory_order_relaxed);
    }
    void inc_trace_recorded(std::uint64_t events, std::uint64_t bytes) noexcept {
        trace_events_recorded_.value.fetch_add(events, std::memory_order_relaxed);
        trace_bytes_recorded_.value.fetch_add(bytes, std::memory_order_relaxed);
    }
    void inc_trace_dropped(std::uint64_t n = 1) noexcept {
        trace_dropped_events_.value.fetch_add(n, std::memory_order_relaxed);
    }

    SchedulerMetricsSnapshot snapshot() const noexcept;
    std::string format_prometheus(std::string_view prefix = "neura_nvm_") const;

private:
    std::vector<WorkerCounters> workers_;

    PaddedAtomic<std::size_t> active_workers_;
    PaddedAtomic<std::size_t> runnable_tasks_approx_;
    PaddedAtomic<std::size_t> live_tasks_;
    PaddedAtomic<std::size_t> parked_tasks_;

    PaddedAtomic<std::uint64_t> tasks_spawned_;
    PaddedAtomic<std::uint64_t> tasks_completed_;
    PaddedAtomic<std::uint64_t> tasks_cancelled_;
    PaddedAtomic<std::uint64_t> tasks_faulted_;
    PaddedAtomic<std::uint64_t> channels_created_;
    PaddedAtomic<std::uint64_t> channel_messages_;
    PaddedAtomic<std::uint64_t> selects_executed_;
    PaddedAtomic<std::uint64_t> timers_fired_;
    PaddedAtomic<std::uint64_t> guards_acquired_;
    PaddedAtomic<std::uint64_t> guards_migrated_;
    PaddedAtomic<std::uint64_t> host_requests_submitted_;
    PaddedAtomic<std::uint64_t> host_requests_completed_;
    PaddedAtomic<std::uint64_t> parallel_map_batches_;

    PaddedAtomic<std::uint64_t> gc_collections_;
    PaddedAtomic<std::uint64_t> gc_cells_reclaimed_;
    PaddedAtomic<std::uint64_t> gc_soft_cells_evicted_;
    PaddedAtomic<std::uint64_t> gc_total_pause_ns_;
    PaddedAtomic<std::uint64_t> gc_max_pause_ns_;
    PaddedAtomic<std::uint64_t> region_private_allocs_;
    PaddedAtomic<std::uint64_t> region_publications_;
    PaddedAtomic<std::uint64_t> region_bulk_reclaimed_;

    PaddedAtomic<std::uint64_t> trace_events_recorded_;
    PaddedAtomic<std::uint64_t> trace_bytes_recorded_;
    PaddedAtomic<std::uint64_t> trace_dropped_events_;
};

} // namespace neura::nvm
