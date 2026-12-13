#pragma once

#include "parallel_trace.hpp"

#include <string>

namespace neura::nvm::parallel_trace::reference {

// Internal experiment: one reference Execution, no clock/device/native
// capabilities, and exactly one supported synchronous host signature.
// Use only within the same runtime build; this is not a compatibility promise.
struct Profile {
    std::uint64_t max_steps = 100'000;
    std::size_t max_events = 64;
    // Bounded overlap-fixture variation; synchronous observations require defaults.
    unsigned overlap_quantum = 1;
    unsigned overlap_variant = 0;
    // Explicit separate manifest domain. Records authoritative task events
    // in the overlap archive, not scheduler decisions or unpublished work.
    bool archive_task_events = false;
    // Test fixture adds eligible scalar tasks before opening the two-sleep
    // scope. The wider logical workload is bound to the archive manifest.
    bool wide_scalar_fixture = false;
    bool archive_channel_commits = false;
    bool archive_select_commits = false;
    bool archive_parked_selects = false;
    // Adds synthetic authority allocation pressure and a fixed heap limit.
    bool authority_gc_fixture = false;
};

struct Report {
    std::uint64_t outcome;
    std::uint64_t steps;
    std::uint64_t requests;
    std::uint64_t peak_tasks;
    std::uint64_t peak_pending;
    // Differential test observations, not additional replayable records.
    std::uint64_t scheduler_events = 0;
    Manifest scheduler_digest{};
    std::uint64_t archived_scheduler_events = 0;
    std::uint64_t archived_channel_commits = 0;
    std::uint64_t archived_select_commits = 0;
    std::uint64_t archived_select_registrations = 0;
    bool operator==(const Report&) const = default;
};

struct Recorded {
    Report report;
    std::vector<std::uint8_t> bytes;
};

enum class Failure { unsupported, incomplete, diverged };

class Error : public std::runtime_error {
public:
    Error(Failure kind, const std::string& message) : std::runtime_error(message), kind(kind) {}
    const Failure kind;
};

// Inputs are copied virtual monotonic observations in request order. This
// API has no real service dispatch. Missing/excess/invalid values, unsupported
// events and exhausted capacity never yield complete trace bytes.
Recorded record(std::span<const std::uint8_t> image, Profile profile,
                std::span<const std::uint64_t> virtual_clock);
Report replay(std::span<const std::uint8_t> image, Profile profile,
              std::span<const std::uint8_t> bytes);

// Separate two-sleep overlap profile. Its virtual clock begins at zero; the
// earliest scope deadline cancels both pending operations. No real providers,
// other completions, retries, or started-request handles are supported.
Recorded record_overlap(std::span<const std::uint8_t> image, Profile profile);
Report replay_overlap(std::span<const std::uint8_t> image, Profile profile,
                      std::span<const std::uint8_t> bytes);

struct ScalarPairCapture {
    Recorded capture;
    unsigned pairs;
    unsigned committed_both;
    unsigned workers_started;
    unsigned workers_stopped;
};

// Explicit test-only native Tier 0 experiment. Uses the same logical
// archive as record_overlap; replay always runs without scalar helpers.
// A scheduler or environment that cannot commit a pair fails closed.
ScalarPairCapture record_overlap_scalar_pairs(std::span<const std::uint8_t> image, Profile profile);

// Explicit queued-worker proof. Records only the same authority
// transitions as record_overlap, never speculative reads or stale jobs.
struct QueuedEvidence {
    unsigned workers;
    unsigned jobs;
    unsigned acquired;
    unsigned applied_transitions;
    unsigned applied_writes;
    unsigned peak_worker_leases;
};
struct QueuedCapture {
    Recorded capture;
    QueuedEvidence evidence;
};
struct QueuedReplay {
    Report report;
    QueuedEvidence evidence;
};
QueuedCapture record_overlap_queued(std::span<const std::uint8_t> image, Profile profile, unsigned workers);
QueuedReplay replay_overlap_queued(std::span<const std::uint8_t> image, Profile profile,
                                   std::span<const std::uint8_t> bytes, unsigned workers);

// Dual escrow has a fixed topology. Single is a distinct, exclusive
// one-worker lease comparator, not a dual-escrow run with fewer workers.
enum class EscrowMode { Single, Dual, Overlapped, OverlappedLocalYield };
struct EscrowEvidence {
    unsigned workers;
    unsigned leases;
    unsigned waves;
    unsigned retired_steps;
    unsigned secondary_steps;
    unsigned returned_steps;
    unsigned applied_writes;
    unsigned authority_steps_while_leased;
    unsigned verified_initial_overlaps;
    unsigned overlapping_frames_dispatched;
    unsigned peak_escrows;
    unsigned peak_initial_graphs;
    unsigned refilled_slots;
    unsigned ordinary_collections;
    unsigned surviving_roots;
    unsigned max_rooted_packets;
    unsigned native_yields;
    unsigned peer_steals;
    unsigned verified_peer_resumes;
};
struct EscrowCapture {
    Recorded capture;
    EscrowEvidence evidence;
};
struct EscrowReplay {
    Report report;
    EscrowEvidence evidence;
};
// For either overlapped mode, width selects native escrow width (2/4/8);
// zero retains that mode's historical default of two. Other modes take zero.
EscrowCapture record_overlap_escrow(std::span<const std::uint8_t> image, Profile profile, EscrowMode mode,
                                    unsigned width = 0);
EscrowReplay replay_overlap_escrow(std::span<const std::uint8_t> image, Profile profile,
                                   std::span<const std::uint8_t> bytes, EscrowMode mode, unsigned width = 0);

inline constexpr std::uint64_t step_limit = std::uint64_t{1} << 32;

} // namespace neura::nvm::parallel_trace::reference
