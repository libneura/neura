#pragma once

#include "nvm/host.hpp"
#include "nvm/scheduler_config.hpp"
#include "nvr/image.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace neura::nvm {

inline constexpr std::array<char, 16> kTraceV5Magic = {
    'N', 'E', 'U', 'R', 'A', '_', 'T', 'R', 'A', 'C', 'E', '_', 'V', '5', '\0', '\0'};

enum class ParallelEventKind : std::uint8_t {
    TaskSpawn = 1,
    TaskDispatch = 2,
    TaskPark = 3,
    TaskWake = 4,
    TaskComplete = 5,
    ScopeCancel = 6,
    ChannelTransfer = 7,
    SelectChoice = 8,
    GuardAcquire = 9,
    TimerFire = 10,
    HostSubmit = 11,
    HostComplete = 12,
    ClockRead = 13,
    RandomSample = 14,
    ParallelMapDecision = 15,
    RunResultHeader = 16,
    RunConfig = 17,

    // Optional telemetry events (>= 128) droppable under TraceOverflowPolicy::DropOptional.
    WorkerSteal = 128,
    GcSafepoint = 129,
    MetricMarker = 130,
};

constexpr bool is_optional_trace_event(ParallelEventKind kind) noexcept {
    return static_cast<std::uint8_t>(kind) >= 128U;
}

// True for committed non-deterministic semantic decisions consumed by replay gating.
constexpr bool is_semantic_replay_event(ParallelEventKind kind) noexcept {
    switch (kind) {
        case ParallelEventKind::TaskSpawn:
        case ParallelEventKind::ChannelTransfer:
        case ParallelEventKind::SelectChoice:
        case ParallelEventKind::GuardAcquire:
        case ParallelEventKind::HostSubmit:
        case ParallelEventKind::HostComplete:
        case ParallelEventKind::ClockRead:
        case ParallelEventKind::RandomSample:
            return true;
        default:
            return false;
    }
}

std::string_view to_string(ParallelEventKind kind) noexcept;

struct ParallelTraceManifest {
    std::uint32_t format_version = 5;
    std::array<std::uint8_t, 32> image_digest{};
    std::uint32_t worker_count = 1;
    std::uint64_t seed = 0;
    std::uint32_t max_tasks = 0;
    std::uint64_t max_steps = 0;
    std::uint64_t max_heap_cells = 0;
    TraceRecordingPolicy recording_policy = TraceRecordingPolicy::Full;
    TraceOverflowPolicy overflow_policy = TraceOverflowPolicy::FailRun;
    bool redacted = false;
    bool truncated = false;
    bool complete = false;
    std::uint32_t chunk_interval = 2048;
    std::vector<std::string> arguments;
};

struct ParallelTraceEvent {
    std::uint64_t commit_seq = 0;
    ParallelEventKind kind = ParallelEventKind::TaskDispatch;
    std::uint64_t task_canonical = 0;
    std::uint64_t related_task_canonical = 0;
    std::uint64_t object_id = 0;
    std::int64_t value_i64 = 0;
    std::uint64_t value_u64 = 0;
    std::uint32_t worker_id = 0;
    std::vector<std::uint8_t> payload;
};

struct ParallelTraceFile {
    ParallelTraceManifest manifest;
    std::vector<ParallelTraceEvent> events;
    std::uint64_t dropped_optional_events = 0;
};

struct TraceDecodeResult {
    bool ok = false;
    ParallelTraceFile trace;
    std::string error;
};

struct ReplayDiagnostic {
    enum class Kind {
        None,
        ProgramDivergence,
        DependencyStall,
        CorruptOrIncompatible,
        EndOfTrace,
    };

    Kind kind = Kind::None;
    std::uint64_t expected_commit_seq = 0;
    ParallelEventKind expected_kind = ParallelEventKind::TaskDispatch;
    std::uint64_t expected_task = 0;
    ParallelEventKind actual_kind = ParallelEventKind::TaskDispatch;
    std::uint64_t actual_task = 0;
    std::string message;
};

bool is_trace_v5(std::span<const std::uint8_t> bytes) noexcept;
bool is_trace_v5_text(std::string_view bytes) noexcept;

// Computes a deterministic SHA-256 digest over all semantic sections of `image`.
std::array<std::uint8_t, 32> compute_image_digest(const nvr::Image& image);

// Binary codecs for host values/requests/completions stored inside Trace v5 payloads.
std::vector<std::uint8_t> encode_host_value(const HostValue& value);
bool decode_host_value(std::span<const std::uint8_t>& cursor, HostValue& out, std::size_t depth = 0);

std::vector<std::uint8_t> encode_host_completion(const HostCompletion& completion);
bool decode_host_completion(std::span<const std::uint8_t> bytes, HostCompletion& out);

std::vector<std::uint8_t> encode_host_arguments(std::span<const HostValue> args);
bool decode_host_arguments(std::span<const std::uint8_t> bytes, std::vector<HostValue>& out);

class ParallelTraceRecorder {
public:
    class Reservation {
    public:
        Reservation() = default;
        ~Reservation();

        Reservation(const Reservation&) = delete;
        Reservation& operator=(const Reservation&) = delete;

        Reservation(Reservation&& other) noexcept;
        Reservation& operator=(Reservation&& other) noexcept;

        bool permitted() const noexcept { return permitted_; }
        bool dropped_optional() const noexcept { return dropped_optional_; }
        bool overflow_failed() const noexcept { return overflow_failed_; }
        bool truncated() const noexcept { return truncated_; }

    private:
        friend class ParallelTraceRecorder;
        ParallelTraceRecorder* owner_ = nullptr;
        bool active_ = false;
        bool permitted_ = false;
        bool dropped_optional_ = false;
        bool overflow_failed_ = false;
        bool truncated_ = false;
        std::size_t reserved_bytes_ = 0;
    };

    static constexpr std::uint64_t kPackingLimit = 4 * 1024 * 1024;

    // SchedulerExclusive is for a run-private sink with all writers
    // serialized by the scheduler and readers only after workers join.
    enum class Access { Shared, SchedulerExclusive };
    ParallelTraceRecorder(ParallelTraceManifest manifest,
                          std::uint64_t max_bytes = 0,
                          SchedulerMetrics* metrics = nullptr, Access access = Access::Shared);

    // Phase 1 (pre-lock): reserves byte budget cleanly under OverflowPolicy.
    Reservation reserve(ParallelEventKind kind, std::size_t payload_bytes = 0);

    // Phase 2 (leaf Level 7 lock): commits a reserved event with monotonic commit_seq.
    std::uint64_t commit_reserved(Reservation reservation, ParallelTraceEvent event);

    // Convenience helper combining reserve + commit in one call.
    // Returns assigned commit_seq, or 0 if skipped/dropped/failed.
    std::uint64_t record(ParallelTraceEvent event);
    // Fast references for payload-free events in the scheduler's commit
    // order. On a dictionary miss use the ordinary reservation and codec.
    template<ParallelEventKind kind>
    void record_fixed(std::uint64_t task, std::uint64_t related, std::uint64_t object,
                      std::int64_t value, std::uint64_t sequence, std::uint32_t worker) {
        static_assert(kind == ParallelEventKind::TaskDispatch || kind == ParallelEventKind::TaskPark ||
                      kind == ParallelEventKind::ChannelTransfer);
        if (access_ == Access::SchedulerExclusive && next_seq_ <= kPackingLimit && !recent_.empty() &&
            !truncated() && (!max_bytes_ || kFixedEventWireBytes <= max_bytes_ - committed_bytes_ - reserved_bytes_) &&
            try_repeat(kind, task, related, object, value, sequence, worker)) {
            ++next_seq_;
            committed_bytes_ += kFixedEventWireBytes;
            if (metrics_) metrics_->inc_trace_recorded(1, kFixedEventWireBytes);
            return;
        }
        record({0, kind, task, related, object, value, sequence, worker, {}});
    }

    void record_dispatches(std::uint64_t task, std::uint32_t worker, std::uint32_t count);

    bool overflow_failed() const noexcept {
        return overflow_failed_.load(std::memory_order_acquire);
    }

    bool truncated() const noexcept {
        return truncated_.load(std::memory_order_acquire);
    }

    std::uint64_t bytes_recorded() const noexcept;
    std::uint64_t event_count() const noexcept;
    std::uint64_t dropped_optional_events() const noexcept;

    void finish();
    ParallelTraceFile snapshot() const;
    // For the pre-persistence policy check. Every host event is literal.
    ParallelTraceFile host_snapshot() const;
    std::vector<std::uint8_t> encode() const;
    bool write_to_file(const std::filesystem::path& path, std::string* error_out = nullptr) const;

    static TraceDecodeResult decode(std::span<const std::uint8_t> bytes);
    static TraceDecodeResult read_from_file(const std::filesystem::path& path);
    static std::vector<std::uint8_t> encode_file(const ParallelTraceFile& file);

private:
    void reserve_run();
    std::uint64_t append_locked(ParallelTraceEvent event, std::size_t bytes);
    void release_reservation(std::size_t bytes) noexcept;
    std::size_t estimate_event_bytes(const ParallelTraceEvent& event) const noexcept;
    void apply_policy(ParallelTraceEvent& event);

    static constexpr std::size_t kFixedEventWireBytes = 1 + 4 + 8 + 1 + 8 + 8 + 8 + 8 + 8 + 4 + 4;
    static constexpr std::size_t kDictionarySize = 4096;
    static std::size_t index(ParallelEventKind kind, std::uint64_t task, std::uint64_t related,
                             std::uint64_t object, std::int64_t value, std::uint32_t worker) {
        return (task ^ (related >> 16) ^ (object * 31) ^ (static_cast<std::uint64_t>(value) * 137) ^
                (worker * 67) ^ (static_cast<unsigned>(kind) * 503)) & (kDictionarySize - 1);
    }
    Access access_;
    ParallelTraceManifest manifest_;
    std::uint64_t max_bytes_ = 0;
    SchedulerMetrics* metrics_ = nullptr;

    mutable std::mutex mutex_;
    std::uint64_t next_seq_ = 1;
    std::uint64_t committed_bytes_ = 0;
    std::uint64_t reserved_bytes_ = 0;
    std::uint64_t dropped_optional_ = 0;
    // A missing sequence between literal events consumes one pair in
    // repeats_: distance to the source event and value_u64 increment.
    struct Recent {
        std::uint64_t sequence = 0;
        std::uint64_t value = 0;
        std::uint64_t task = 0, related = 0, object = 0;
        std::int64_t signed_value = 0;
        std::uint32_t worker = 0;
        ParallelEventKind kind{};
    };

    // The dictionary is a hint. Check all fields and the exact delta,
    // including across intervening literals and other repeated events.
#if defined(__GNUC__) || defined(__clang__)
    [[gnu::always_inline]]
#endif
    bool try_repeat(ParallelEventKind kind, std::uint64_t task, std::uint64_t related,
                    std::uint64_t object, std::int64_t value, std::uint64_t sequence,
                    std::uint32_t worker) {
        auto& prior = recent_[index(kind, task, related, object, value, worker)];
        const auto distance = next_seq_ - prior.sequence;
        const auto delta = sequence - prior.value;
        if (!prior.sequence || distance > UINT16_MAX || sequence < prior.value || delta > 255 ||
            prior.task != task || prior.kind != kind || prior.worker != worker ||
            prior.related != related || prior.object != object || prior.signed_value != value) return false;
        if (repeats_.size() == 16384) reserve_run();
        repeats_.push_back(static_cast<std::uint32_t>(distance | (delta << 16)));
        prior.sequence = next_seq_;
        prior.value = sequence;
        return true;
    }

    std::vector<Recent> recent_;
    std::vector<std::uint32_t> repeats_;
    std::vector<ParallelTraceEvent> events_;
    std::atomic<bool> overflow_failed_{false};
    std::atomic<bool> truncated_{false};
};

// Deterministic sequence gate supporting both 1-worker replay of N-worker
// traces and N-worker replay, virtualizing nondeterminism & host operations.
class ParallelTraceReplayer {
public:
    enum class GateOutcome {
        Matched,
        WaitTurn,
        Diverged,
    };

    struct GateResult {
        GateOutcome outcome = GateOutcome::Diverged;
        ParallelTraceEvent event{};
        ReplayDiagnostic diagnostic{};
    };

    ParallelTraceReplayer(ParallelTraceFile trace, const nvr::Image& image,
                          std::span<const std::string> arguments);

    bool valid() const noexcept { return valid_; }
    const ReplayDiagnostic& validation_error() const noexcept { return validation_error_; }
    const ParallelTraceManifest& manifest() const noexcept { return trace_.manifest; }
    const ParallelTraceFile& trace() const noexcept { return trace_; }
    std::size_t total_events() const noexcept { return trace_.events.size(); }
    std::size_t cursor() const noexcept;
    bool at_end() const noexcept;

    // Attempts to match the next deterministic event at `cursor_`.
    // - If `events[cursor_]` matches `(expected_kind, task_canonical)` and optional `object_id`:
    //   advances `cursor_` and returns Matched(event).
    // - If `events[cursor_]` belongs to another task, checks whether `task_canonical`
    //   actually has `expected_kind` strictly later ahead of its own timeline:
    //     * if yes, returns WaitTurn (caller parks cleanly without holding locks);
    //     * if no (this task reached a different operation than its next recorded event),
    //       returns Diverged with structured diagnostics.
    // - If `events[cursor_]` is for THIS task but differs in kind/object, returns Diverged.
    GateResult try_consume(ParallelEventKind expected_kind,
                           std::uint64_t task_canonical,
                           std::optional<std::uint64_t> expected_object_id = std::nullopt,
                           std::optional<std::uint64_t> expected_related_task = std::nullopt);

    // Same as `try_consume`, but skips scheduling/telemetry events (`!is_semantic_replay_event`)
    // so deterministic replay tolerates arbitrary worker dispatch/park/wake interleavings.
    GateResult try_consume_committed(ParallelEventKind expected_kind,
                                     std::uint64_t task_canonical,
                                     std::optional<std::uint64_t> expected_object_id = std::nullopt,
                                     std::optional<std::uint64_t> expected_related_task = std::nullopt);

    // Checks if an asynchronous host completion is next for `request_seq` at cursor.
    std::optional<ParallelTraceEvent> try_peek_current() const;

    // Reports exact missing/stalled event when all mutators are parked in WaitTurn.
    ReplayDiagnostic diagnose_stall() const;

    std::uint64_t current_cursor_seq() const noexcept;

private:
    GateResult try_consume_impl(ParallelEventKind expected_kind,
                                std::uint64_t task_canonical,
                                std::optional<std::uint64_t> expected_object_id,
                                std::optional<std::uint64_t> expected_related_task,
                                bool semantic_only);
    void advance_past_optional_locked() noexcept;
    void advance_past_non_semantic_locked() noexcept;

    ParallelTraceFile trace_;
    bool valid_ = false;
    ReplayDiagnostic validation_error_;
    mutable std::mutex mutex_;
    std::size_t cursor_ = 0;
    std::optional<ReplayDiagnostic> sticky_error_;
};

} // namespace neura::nvm
