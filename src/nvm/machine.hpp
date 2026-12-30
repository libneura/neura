#pragma once

#include "host.hpp"
#include "jit/jit.hpp"
#include "nvr/image.hpp"
#include "nvm/scheduler_config.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#ifndef NEURA_WASM_RUNTIME
namespace neura::server { class InitializedAppRecord; }
#endif

namespace neura::nvm {

#ifndef NEURA_WASM_RUNTIME
namespace detail { bool probe_opaque_scalar_frame_window(); struct ResidentHostWaitProbe; }
#endif

class GraphDevice;
class Fleet;
class TierCache;
class TierTimes;
class TaskClock;
class ParallelTraceRecorder;
class ParallelTraceReplayer;
class ResourceBudget;
struct RunResult;

struct TaskDumpRequest;
class ScheduleChooser;
class TaskObserver;
class ObservableStream;
class ResidentSpawnAuthority;
class ResidentFifoAuthority;
class ReferenceI32FieldAuthority;
struct WriterProvenanceProbe;
struct ResidentSpawnCut;

// Test hooks of the shadow-run oracle of NEURA_TIER_CHECK=2
// (docs/runtime/NVM.md, "Controls"; src/nvm/tier_shadow.inc). A run given
// hooks runs the oracle whatever the environment says, wherever
// NEURA_TIER_CHECK=2 would. Tests only.
struct TierShadowHooks {
    // What the oracle changes in the run itself (not in its shadow) at the
    // first sync point at or after step `at_step` where there is such a
    // thing to change, so that a test can see the difference reported. It
    // changes one thing once, in the run or a parallel item of it.
    enum class Perturb : std::uint8_t {
        None,
        // The first initialized slot of the innermost frame whose type is
        // not a reference: its lowest bit flips.
        SlotValue,
        // The first initialized slot of the innermost frame: uninitialized.
        SlotInitialized,
        // The innermost frame's block: the next block of its function.
        FrameBlock,
        // The first initialized global whose type is not a reference: its
        // lowest bit flips.
        Global,
        // The first object, by handle, with an initialized field whose type
        // is not a reference: the field's lowest bit flips.
        HeapField,
        // The first object, by handle, with an initialized field: uninitialized.
        HeapInitialized,
        // The first list, by handle: its version is one more.
        ListVersion,
        // The first pointer storage handle (NVR 1.11), by handle: it is no
        // longer marked as storage. It keeps its group, so nothing is
        // released twice.
        StorageHandle,
        // The live heap cells: one more.
        LiveCells,
        // The registered soft cells (NVR 1.13): the latest one registered
        // again.
        SoftCells,
        // The soft cells cleared at the heap limit: one more.
        SoftEvictions,
        // The live stack cells (NVR 1.7): one more.
        StackCells,
        // The innermost open storage region of the running task (NVR 1.7):
        // owned by the next frame depth.
        RegionDepth,
        // The released handles (NVR 1.7): one more, the next handle to be
        // assigned.
        ReleasedHandles,
        // The step count: one more.
        Steps,
        // The first channel, by handle, holding a value: the lowest bit of
        // the oldest value flips.
        ChannelBuffer,
        // The lowest-numbered task: one more committed select.
        TaskSelects,
        // The lowest-numbered started host request (NVR 1.14): its
        // cancel-sent flag flips.
        StartedRequest,
    };
    Perturb perturb = Perturb::None;
    std::uint64_t at_step = 0;
    // Set once the perturbation is made.
    bool perturbed = false;
    // Receives the report of the first difference instead of standard
    // error, and the run goes on without its shadow; without it, the
    // report is printed and the process aborts.
    std::function<void(const std::string&)> report;
    // Receives the line saying the oracle is not applied to a run instead
    // of standard error.
    std::function<void(const std::string&)> notice;
    // Compares the heaps at every sync point, as NEURA_TIER_CHECK_HEAP=1.
    bool every_heap = false;
    // Sync points reached, counted over the run and its parallel items.
    std::uint64_t syncs = 0;
};

// Test-only value-copy observer of committed ordinary scalar transfers.
// The callback runs on the reference authority and must not re-enter it.
struct ChannelCommit {
    enum class Kind : std::uint8_t { BufferedSend = 1, BufferedReceive, HandOffSend, HandOffReceive,
                                     CancelledSend, CancelledReceive, Unsupported };
    Kind kind;
    std::uint64_t tick, task, channel, peer;
    std::uint64_t value;
};
struct ParkedSelectCommit {
    enum class Stage : std::uint8_t { Registered = 1, Delivered = 2, Cancelled = 3 };
    Stage stage;
    std::uint64_t tick, task, generation, left_channel, right_channel;
    std::uint32_t arm;
};
// Copied eligibility for one ordinary scalar rendezvous. No managed
// values, frame locations, physical executor identity, or leases escape.
struct PlainHandoffClaim {
    std::uint64_t tick, sender, receiver, channel, arrival;
    std::uint32_t value;
};
class ChannelCommitObserver {
public:
    virtual ~ChannelCommitObserver() = default;
    virtual void committed(const ChannelCommit& event) = 0;
    // Separate test-only profile. A mismatch may throw to abandon the
    // replay, before this FIFO entry, payload or receiver is changed.
    virtual bool checks_plain_handoff(std::uint64_t) const { return false; }
    virtual void before_plain_handoff(const PlainHandoffClaim&) {}

    virtual bool allows_immediate_select() const { return false; }
    virtual bool allows_parked_select() const { return false; }
    virtual void parked_select(const ParkedSelectCommit&) {}
    // Exactly two distinct ready buffered receive arms, one committed.
    virtual void selected(std::uint64_t, std::uint64_t, std::uint32_t, std::uint64_t, std::uint64_t) {}
};

// Optional internal scalar join evidence. The same canonical authority
// observes both native-worker sourced and reference results; no pointers,
// physical slots, lease ids or mutable frames leave the commit boundary.
struct JoinCommit {
    enum class Kind : std::uint8_t { Parked = 1, Immediate, Unsupported };
    Kind kind;
    std::uint64_t tick, parent, child, scope;
    std::uint32_t value;
};
class JoinCommitObserver {
public:
    virtual ~JoinCommitObserver() = default;
    // Runs after the result write, before any parked parent is made runnable.
    virtual void committed(const JoinCommit&) = 0;
};

// Bounds a run enforces. Exhaustion traps at the operation that would exceed
// the bound, before the allocation, frame, or block it would start.
// Internal evidence for the native Tier 0 scalar-pair experiment. Only the
// reference dispatcher writes this; evaluator workers own detached packets.
struct ScalarPairEvidence {
    unsigned pairs = 0;
    unsigned commits = 0;
    unsigned both_committed_pairs = 0;
    unsigned blocks_evaluated = 0;
    unsigned blocks_committed = 0;
    unsigned multi_block_slices = 0;
    unsigned workers_started = 0;
    unsigned workers_stopped = 0;
    // Tests can stop startup after the first worker without relying on OS
    // thread exhaustion. The normal experiment always starts both workers.
    unsigned simulate_startup_failure_after = ~0U;

    // Zero keeps the synchronized proof mode. Otherwise use that many
    // persistent queued slice workers (up to eight).
    unsigned queued_workers = 0;
    // Test-only controls. Default queued lookahead never waits for a result.
    bool verify_initial_worker_barrier = false;
    bool verify_wait_for_result = false;
    bool verify_late_result = false;
    unsigned queued_jobs = 0;
    unsigned acquired_jobs = 0;
    unsigned late_jobs = 0;
    unsigned peak_worker_leases = 0;
    unsigned worker_transitions = 0;
    unsigned worker_writes = 0;
    unsigned rejected_transitions = 0;
    bool verify_reject_first_transition = false;
    // Optional authority-side H1 isolation gate for rooted task frames. No
    // managed operation, references or permits are sent to scalar workers.
    bool verify_task_heap_permits = false;
    unsigned private_root_packets = 0;
    unsigned private_root_refusals = 0;
    unsigned private_root_matches = 0;
    unsigned private_root_expirations = 0;
    unsigned private_root_gc_expirations = 0;
    // Exclusive serial-authority experiment, separate from lookahead. One
    // detached worker owns the chosen scalar prefix until terminal return.
    bool exclusive_scalar_lease = false;
    unsigned leases_issued = 0;
    unsigned leases_settled = 0;
    unsigned steps_reserved = 0;
    unsigned steps_retired = 0;
    unsigned steps_returned = 0;
    unsigned terminal_lease_traps = 0;
    // Separate queued-only experimental terminal read. Workers receive a
    // bounded scalar snapshot, never object IDs or managed memory.
    bool verify_copied_private_reads = false;
    unsigned copied_private_read_packets = 0;
    unsigned copied_private_reads_committed = 0;
    unsigned copied_private_reads_declined = 0;
    // Worker writes a detached private transaction; only the VM publishes.
    bool verify_copied_private_writes = false;
    unsigned copied_private_write_packets = 0;
    unsigned copied_private_writes_committed = 0;
    unsigned copied_private_writes_declined = 0;
    bool verify_reject_first_private_transaction = false;
    unsigned private_transaction_rejections = 0;
    bool verify_worker_region_arenas = false;
    unsigned worker_region_arrays_issued = 0;
    unsigned worker_region_arrays_committed = 0;
    unsigned worker_region_arrays_adopted = 0;
    bool verify_worker_wide_tenure = false;
    unsigned worker_region_arrays_resumed = 0;
    unsigned worker_region_arrays_declined = 0;
    unsigned worker_region_array_limits = 0;
    bool dual_scalar_escrow = false;
    unsigned dual_waves = 0;
    unsigned secondary_frames_dispatched = 0;
    unsigned secondary_steps_retired = 0;
    unsigned secondary_frames_discarded = 0;
    // Use the real collector while two authority-owned frames are escrowed,
    // before either detached scalar worker can run. Off by default.
    bool verify_dual_escrow_roots = false;
    unsigned escrow_packets_registered = 0;
    unsigned escrow_packets_unpinned = 0;
    unsigned escrow_packet_collections = 0;
    unsigned escrow_pairs_with_live_roots = 0;
    unsigned escrow_packet_roots = 0;
    // Separate native Tier 0 proof: other runnable tasks can remain leased
    // while the reference authority executes the current task.
    bool overlapping_scalar_escrows = false;
    bool verify_escrow_overlap = false;
    unsigned independent_turns = 0;
    unsigned overlap_verified = 0;
    unsigned overlap_frames_dispatched = 0;
    unsigned overlap_budget_revocations = 0;
    // Ordinary allocation/limit-triggered sweeps, separate from the
    // optional pre-worker diagnostic collection.
    unsigned escrow_ordinary_collections = 0;
    unsigned escrow_ordinary_both_rooted = 0;
    unsigned escrow_ordinary_surviving_roots = 0;
    unsigned escrow_ordinary_max_rooted_packets = 0;
    // Opt-in natural allocation proof while resident copied-graph workers
    // have acknowledged and parked their own exact typed root views.
    bool verify_resident_root_safepoint = false;
    unsigned resident_root_collections = 0;
    unsigned resident_root_workers = 0;
    unsigned resident_root_exclusive = 0;
    unsigned resident_root_resumptions = 0;
    unsigned overlap_worker_count = 2;
    unsigned peak_overlapping_escrows = 0;
    unsigned peak_overlap_graphs = 0;
    unsigned refilled_escrow_slots = 0;
    bool yield_overlapping_scalar_prefixes = false;
    bool verify_scalar_steal = false;
    unsigned overlap_native_yields = 0;
    unsigned overlap_native_steals = 0;
    unsigned overlap_verified_steals = 0;
    // Single-exclusive-worker proof: yield the actual scalar cursor and
    // reject its old ownership tenure when that same worker reacquires it.
    bool verify_scalar_claim_isolation = false;
    unsigned scalar_legacy_attempts_rejected = 0;
    unsigned scalar_old_same_worker_claims_rejected = 0;
    // Internal Tier 0: one scalar zero-capacity FIFO rendezvous handoff.
    bool worker_channel_wake = false;
    unsigned worker_channel_wakes = 0;
    unsigned worker_select_wakes = 0;
    unsigned worker_channel_stale_permits = 0;
    unsigned worker_channel_cancelled_leases = 0;
    // Internal Tier 0: a worker-computed scalar child returns to its exact
    // uncancellable parked plain join through the canonical authority.
    bool worker_join_completion = false;
    bool verify_reject_first_worker_join = false;
    unsigned worker_join_returns = 0;
    unsigned worker_join_wakes = 0;
    unsigned worker_join_stale_permits = 0;
    unsigned worker_join_cancelled_leases = 0;
};

// Internal one-operation native heap-read receipt, not a supported mode.
struct WorkerHeapReadEvidence {
    static constexpr unsigned max_reads = 32;
    unsigned handoffs = 0;
    unsigned reads = 0;
    unsigned bounds = 0;
    unsigned refused = 0;
    unsigned settled = 0;
    unsigned frame_migrations = 0;
    unsigned nested_hook_migrations = 0;
    bool verify_paired_reads = false;
    unsigned paired_waves = 0;
    unsigned simultaneous_borrows = 0;
    unsigned paired_secondary_commits = 0;
    unsigned paired_secondary_discarded = 0;
    bool verify_paired_read_collection = false;
    unsigned paired_collections = 0;
    unsigned paired_collector_roots = 0;
    unsigned paired_collector_other_roots = 0;
    unsigned paired_collection_scheduler_resources = 0;
    unsigned paired_collection_admission_refusals = 0;
    bool verify_private_writes = false;
    unsigned private_writes = 0;
    unsigned private_write_bounds = 0;
    unsigned private_write_refused = 0;
};

// Internal FIFO reservation proofs. Native store and pure scalar profiles
// are separately opt-in; ordered retirement always remains authority-only.
struct ReferencePairReservationEvidence {
    bool rollback_first = false;
    unsigned reservations = 0;
    unsigned completed = 0;
    unsigned budget_refusals = 0;
    unsigned forced_rollbacks = 0;
    unsigned reserved_steps = 0;
    unsigned retired_steps = 0;
    unsigned returned_steps = 0;
    bool reject_capacity_first = false;
    // Read only by local allocation instrumentation in the test runner.
    bool publication_in_progress = false;
    unsigned capacity_refusals = 0;
    bool verify_native_stores = false;
    bool withdraw_first_native_owner = false;
    std::atomic<bool>* allocation_fence = nullptr;
    unsigned native_grants = 0;
    unsigned both_live_borrows = 0;
    unsigned native_writes = 0;
    unsigned native_refusals = 0;
    unsigned lost_owner_aborts = 0;
    unsigned verified_untouched_neighbors = 0;
    unsigned zero_words = 0;
    unsigned high_words = 0;
    unsigned native_worker_start_limit = 8; // Test a partial startup without an OS fault.
    unsigned native_worker_starts = 0;
    unsigned native_worker_joins = 0;
    unsigned native_worker_park_cycles = 0;
    unsigned native_reused_waves = 0;
    unsigned stale_wave_refusals = 0;
    unsigned stale_native_claim_refusals = 0;
    bool verify_native_scalar_fragments = false;
    unsigned scalar_fragment_grants = 0;
    unsigned scalar_fragments_overlapped = 0;
    unsigned scalar_graph_steps = 0;
    unsigned scalar_trap_refusals = 0;
    unsigned scalar_cancel_refusals = 0;
    unsigned native_scalar_width = 2;
    unsigned scalar_peak_wave = 0;
    unsigned scalar_root_packet_migrations = 0;
    unsigned scalar_root_handles = 0;
    bool verify_native_scalar_steal = false;
    unsigned scalar_stolen_continuations = 0;
    unsigned scalar_stolen_graph_steps = 0;
    unsigned scalar_local_continuations = 0;
    unsigned scalar_stale_steal_claim_refusals = 0;
    unsigned scalar_poll_steps = 0;
    unsigned scalar_interior_polls = 0;
    unsigned wide_store_poll_steps = 0;
    unsigned wide_store_interior_polls = 0;
    bool verify_native_writer_handoff = false;
    bool reject_first_native_writer_handoff = false;
    unsigned native_writer_migrations = 0;
    unsigned native_writer_prearm_aborts = 0;
    unsigned native_writer_stale_refusals = 0;
    bool verify_native_join_park = false;
    bool reject_first_native_join_park = false;
    unsigned native_join_parks = 0;
    unsigned native_join_wakes = 0;
    unsigned native_join_resumes = 0;
    unsigned native_join_immediate_refusals = 0;
    unsigned native_join_commit_refusals = 0;
    bool verify_native_join_reissue = false;
    bool reject_first_native_join_reissue = false;
    unsigned native_join_reissues = 0;
    unsigned native_join_reissue_refusals = 0;
    unsigned native_join_reissue_reference_dispatches = 0;
    unsigned native_join_reissue_spent_refusals = 0;
    unsigned native_join_reissue_stolen_tenures = 0;
    bool verify_native_scalar_object_stores = false;
    unsigned native_scalar_object_grants = 0;
    unsigned native_scalar_object_alias_refusals = 0;
    unsigned native_scalar_object_trap_refusals = 0;
    unsigned native_scalar_object_width = 2;
    unsigned native_scalar_object_peak_width = 0;
    unsigned native_scalar_object_prefix_refusals = 0;
    unsigned native_scalar_object_min_rows = 0;
    unsigned native_scalar_object_max_rows = 0;
    unsigned native_scalar_object_second_words = 0;
    unsigned native_scalar_object_second_backings = 0;
    unsigned native_scalar_object_published_refusals = 0;
    bool use_worker_writer_projection = false;
    bool witness_worker_writer_projection = false;
    bool refuse_first_worker_writer_projection = false;
    unsigned native_writer_projection_waves = 0;
    unsigned native_writer_projection_overlaps = 0;
    unsigned native_writer_projection_rows = 0;
    unsigned native_writer_computed_rhs = 0;
    unsigned native_writer_projection_revoked = 0;
    bool use_worker_writer_snapshot = false;
    bool refuse_first_writer_snapshot = false;
    unsigned native_writer_snapshot_refusals = 0;
    unsigned native_writer_snapshot_stale_refusals = 0;
    unsigned native_writer_snapshot_stores = 0;
    WriterProvenanceProbe* writer_provenance = nullptr;
    unsigned native_writer_provenance_refusals = 0;
};

// Private Tier-0 proof: prepare bounded scalar Spawn storage separately from
// the single canonical authority's allocation-free publication.
struct PreparedSpawnEvidence {
    bool reject_first_after_preparation = false;
    // Deliberately limited to the typed/plain post-wake proof.
    bool compose_join_reissue = false;
    unsigned reject_after_prepared_commits = 0;
    std::uint64_t injected_rejected_child = 0;
    unsigned injected_child_join_refusals = 0;
    unsigned prepared = 0;
    unsigned committed = 0;
    unsigned unjoinable_commits = 0;
    unsigned fieldless_authority_bindings = 0;
    unsigned composed_child_receipts = 0;
    unsigned unstamped_join_refusals = 0;
    unsigned preparation_refusals = 0;
    unsigned scalar_refusals = 0;
    unsigned size_refusals = 0;
    unsigned spent_refusals = 0;
    unsigned canonical_capacity_collections = 0;
    unsigned canonical_heap_traps = 0;
    unsigned canonical_task_traps = 0;
    std::atomic<bool>* allocation_fence = nullptr;
};

// Private interpreter execution policy. No CLI, SDK or default-mode promise.
enum class SchedulerExecution : std::uint8_t { Reference, ResidentScope, ResidentScopePair, ResidentScopeChannels, ResidentScopePairChannels, ResidentScopeReduction,
    ResidentScopeCohort, ResidentScopeCohortQ2, ResidentScopeQ2HelperBridge, ResidentScopeReadySend,
    ResidentNumericPollAdoption };

// Internal witness for exact ordinary scalar publication; no release toggle.
struct ResidentNumericPollStats {
    std::uint64_t waves = 0, overlaps = 0, value_overlaps = 0, adopted = 0, peer_rows = 0, roots = 0,
        trap_rollbacks = 0, trap_peer_mutated = 0, failed_rollbacks = 0, stale_peers = 0, credit_refusals = 0;
    std::uint64_t trap_a = 0, trap_b = 0, trap_tick = 0, trap_before = 0;
    std::uint64_t first_task = 0, first_peer = 0, first_tick = 0, first_step = 0, first_offer_step = 0;
    std::uint64_t previous_word = 0, updated_word = 0, copied_previous_word = 0;
    std::uint64_t peer_tick = 0;
    std::array<std::uint64_t, 2> peer_steps{};
    std::array<std::uint32_t, 2> peer_blocks{};
    std::uint32_t function = nvr::absent, block = nvr::absent, peer_function = nvr::absent;
};

// Internal focused VM instrumentation, never a runtime option. The caller
// owns both this record and the optional C++ allocation tripwire.
struct ResidentRequeueProbe {
    std::atomic<bool>* allocation_fence = nullptr;
    bool reject_first_staged_successor = false;
    std::uint64_t entered_fence = 0, left_fence = 0, rejected_successors = 0;
};

// Internal tests of the prepared single ordinary handoff; not a runtime setting.
struct ResidentReadySendProbe {
    std::atomic<bool>* allocation_fence = nullptr;
    bool reject_first_wait_stamp = false;
    std::uint64_t entered_fence = 0, left_fence = 0, rejected_stamps = 0;
    bool abort_first_wake_open = false, refuse_first_wake_reservation = false;
    std::uint64_t reserved_wakes = 0, sealed_wakes = 0, published_reserved_wakes = 0, aborted_unchanged = 0;
    std::uint64_t api_refusals_unchanged = 0;
    bool refuse_first_reverse_reservation = false;
    std::uint64_t reverse_entered = 0, reverse_left = 0, reverse_reserved = 0, reverse_sealed = 0,
                  reverse_published = 0, reverse_api_refusals_unchanged = 0;
    bool abort_first_park_open = false, refuse_first_park_reservation = false;
    std::uint64_t park_reserved = 0, park_sealed = 0, park_committed = 0, park_aborted_unchanged = 0,
                  park_api_refusals_unchanged = 0, first_reserved_park_step = 0,
                  park_frame_fifo_checks = 0, park_rooted_packets = 0;
    std::uint64_t first_reverse_waiter = 0, first_reverse_step = 0;
    std::uint32_t first_reverse_offer = 0;
};

// Private sent-to-next-choice diagnostic, separate from logical accounting.
struct ResidentPendingTurnProbe {
    bool reject_first_result = false, reject_first_choice = false;
    std::uint64_t previews = 0, sealed = 0, selected = 0, applied = 0, discarded = 0;
    std::uint64_t rejected_results = 0, rejected_choices = 0;
    struct Witness {
        std::uint64_t sender = 0, receiver = 0, peer = 0, channel = 0, park_tick = 0;
        std::uint64_t send_tick = 0, selected_tick = 0, send_step = 0, applied_step = 0, frame_epoch = 0;
        std::uint32_t site = nvr::absent, block = nvr::absent;
    } first;
    struct Joined {
        std::uint64_t parent = 0, child = 0, scope = 0, park_tick = 0, wake_tick = 0, wake_step = 0;
        std::uint32_t destination = nvr::absent, bits = 0;
    } joined;
    std::uint64_t joins_sealed = 0, joins_applied = 0, joins_woken = 0;
};

// Internal detached mailbox diagnostics. The gate is for a deterministic
// test controller only; authority never waits on it to publish a Send.
struct ResidentDetachedTurnProbe {
    struct Gate {
        static constexpr unsigned WorkerHeld = 1, SendPublished = 2, Release = 4, Closed = 8;
        std::atomic<unsigned> events{0};
    };
    Gate* gate = nullptr;
    bool reject_first_tenure = false, reject_first_choice = false;
    std::uint64_t offered = 0, sealed = 0, chosen = 0, applied = 0, expired = 0, rejected = 0, rejected_choices = 0;
    std::uint64_t send_step = 0, applied_step = 0, sender = 0, receiver = 0, peer = 0;
    std::uint64_t send_tick = 0, selected_tick = 0, attempts = 0, closed = 0;
    std::uint32_t function = nvr::absent, block = nvr::absent;
};

// Internal copied-only execution, with no borrowed-wave workers in the run.
// Evidence object must outlive its Execution. The gate flags are tests only.
struct ResidentCopyWindow {
    unsigned width = 1;
    std::uint64_t work_credit = 5'000'000;
    unsigned start_limit = 8;
    bool witness_out_of_order = false;
    bool reject_first_receipt = false;
    std::uint64_t offers = 0, native_rows = 0, fallback_rows = 0, revoked = 0;
    std::uint64_t started = 0, joined = 0, peak_physical_slots = 0, peak_semantic_slots = 0;
    std::uint64_t issued_work = 0, credit_refusals = 0, stale = 0;
    std::uint64_t window_misses = 0, out_of_order = 0, authority_steps_while_held = 0;
    std::uint64_t first_late_task = 0, first_early_task = 0, later_accepted = 0;
    unsigned producing_workers = 0;
};

// Internal copied-command resident qualification. Not a scheduler policy.
// Caller owns this evidence and keeps it alive through Execution teardown.
struct ResidentIndependentPairProbe {
    bool reject_first_peer = false;
    std::uint64_t offered = 0, graph_overlaps = 0, primary_while_peer_running = 0;
    std::uint64_t retired_peers = 0, revoked_peers = 0, stale_peer = 0;
    std::uint64_t native_starts = 0, native_joins = 0, no_credit = 0;
    std::uint64_t first_primary_step = 0, first_primary_task = 0, first_peer_task = 0;
    std::uint64_t applied_primary_traps = 0, duplicate_receipts_refused = 0;
};

// Internal qualification snapshot. The payload is a checked, copied i32
// word only. Non-Receive and non-Done outcomes never carry it.
struct ResidentChannelReceiptStats {
    struct Delivered {
        std::uint64_t task = 0, park_tick = 0, channel = 0;
        std::uint32_t payload = 0, function = nvr::absent, cursor = nvr::absent, slot = nvr::absent;
    };
    std::uint64_t staged = 0, selected = 0, unselected_at_stop = 0, stale_receipts_refused = 0;
    std::uint64_t received = 0, sent = 0, closed = 0, cancelled = 0;
    Delivered first_received, last_received;
};

struct ResidentScopeStats {
    struct ChannelWake {
        std::uint64_t task = 0, park_tick = 0, channel = 0;
        nvr::SchedulerOutcome outcome = nvr::SchedulerOutcome::Cancelled;
        bool operator==(const ChannelWake&) const = default;
    };
    std::uint64_t workers_started = 0, workers_joined = 0;
    std::uint64_t submitted = 0, claimed = 0, yielded = 0, parked = 0, woken = 0, completed = 0;
    std::uint64_t join_parks = 0, scope_parks = 0;
    std::uint64_t stale_claims_refused = 0, stale_wakes_refused = 0, late_wakes_refused = 0, stopped_claims = 0;
    std::uint64_t rooted_worker_blocks = 0, returned_frame_packets = 0, worker_child_graphs = 0;
    std::uint64_t reference_operand_blocks = 0;
    std::uint64_t pairs_issued = 0, paired_graph_overlaps = 0;
    std::uint64_t peer_steps_retired = 0, peer_steps_revoked = 0;
    std::uint64_t pair_budget_refusals = 0, pair_cancel_refusals = 0, pair_head_refusals = 0;
    std::uint64_t send_parks = 0, receive_parks = 0;
    std::uint64_t channel_delivered = 0, channel_closed = 0, channel_cancelled = 0;
    std::uint64_t late_channel_wakes_refused = 0, stopped_channel_waits = 0;
    std::uint64_t channel_pair_overlaps = 0, channel_pair_peer_retired = 0, channel_pair_peer_revoked = 0;
    std::uint64_t channel_pair_overlapping_primary_traps = 0;
    std::uint64_t channel_pair_head_refusals = 0, channel_pair_budget_refusals = 0, channel_pair_cancel_refusals = 0;
    std::array<ChannelWake, 2> first_channel_pair{};
    std::uint64_t capsule_rooted_children = 0, capsule_cross_function_overlaps = 0;
    std::uint64_t stale_capsule_receipts_refused = 0;
    std::uint64_t prepared_poll_requeues = 0, staged_poll_requeue_refusals = 0;
    std::uint64_t reductions_issued = 0, reduction_blocks = 0, multi_block_reductions = 0;
    std::uint64_t reduction_budget_refusals = 0, reduction_cancel_refusals = 0;
    std::uint64_t reduction_poll_stops = 0, reduction_overflows = 0, reduction_traps = 0;
    std::uint64_t reduction_branch_steps = 0;
    struct WholeTurnWitness {
        std::uint64_t task = 0, tick = 0, first_step = 0, last_step = 0;
        std::uint32_t function = nvr::absent, first_block = nvr::absent, last_block = nvr::absent;
    };
    WholeTurnWitness first_whole_turn;
    std::uint64_t whole_turn_yields = 0, whole_turn_multi_block = 0, whole_turn_traps = 0;
    std::uint64_t whole_turn_call_boundaries = 0, whole_turn_return_boundaries = 0, whole_turn_scheduler_boundaries = 0;
    std::uint64_t whole_turn_other_boundaries = 0, whole_turn_uninitialized = 0, whole_turn_credit_refusals = 0;
    std::uint64_t whole_turn_cancel_refusals = 0, whole_turn_midturn_poll_refusals = 0, whole_turn_uncontended_polls = 0;
    std::uint64_t cohorts_issued = 0, cohorts_overlapped = 0, cohorts_distinct_functions = 0;
    std::uint64_t cohorts_retired = 0, cohort_peer_turns = 0, cohort_middle_traps = 0;
    std::uint64_t cohort_budget_refusals = 0, cohort_endpoint_refusals = 0, cohort_suffix_restores = 0;
    std::uint64_t cohort_head_refusals = 0, cohort_unspent_on_trap = 0;
    std::uint64_t cohort_effect_rollbacks = 0, cohort_credit_rollbacks = 0, cohort_stale_result_refusals = 0;
    std::array<WholeTurnWitness, 3> first_cohort{};
    struct Q2Witness {
        std::uint64_t first_poll_step = 0;
        std::uint32_t first_poll_cursor = nvr::absent;
        std::uint32_t repeated_after_poll = 0;
    };
    std::array<Q2Witness, 3> first_q2_cohort{};
    std::uint64_t q2_cohort_retained_polls = 0, q2_cohort_repeated_after_poll = 0;
    struct HelperBridgeWitness {
        std::uint64_t task = 0, tick = 0, call_step = 0, return_step = 0, suffix_first = 0, suffix_last = 0;
        std::uint64_t prior_root_epoch = 0, suffix_root_epoch = 0, returned_word = 0;
        std::uint32_t caller = nvr::absent, call_cursor = nvr::absent, callee = nvr::absent;
        std::uint32_t return_cursor = nvr::absent, resume = nvr::absent, final_poll = nvr::absent;
        bool rooted_caller = false;
    };
    HelperBridgeWitness first_helper_bridge;
    std::uint64_t helper_calls = 0, helper_returns = 0, helper_suffixes = 0;
    std::uint64_t helper_credit_cuts = 0, helper_second_poll_refusals = 0, helper_call_collections = 0;
    struct ReadySendWitness {
        std::uint64_t sender = 0, receiver = 0, channel = 0, park_tick = 0, tick = 0, step = 0;
        std::uint64_t native_root = 0, native_step = 0, call_step = 0;
        std::uint32_t payload = 0, prior_ready = 0;
        std::uint32_t native_function = nvr::absent, native_block = nvr::absent;
        std::uint32_t call_block = nvr::absent, send_function = nvr::absent, send_block = nvr::absent;
    };
    ReadySendWitness first_ready_send, first_numeric_ready_send;
    std::uint64_t prepared_ready_sends = 0, numeric_ready_sends = 0, ready_send_refusals = 0;
    std::uint64_t local_continue_stops = 0, local_trap_stops = 0, local_failed_graph_stops = 0;
    std::uint64_t local_assignment_words = 0, local_checked_handbacks = 0;
    std::uint64_t opaque_projection_blocks = 0, opaque_child_projections = 0;
    std::uint64_t resident_field_reads = 0, resident_field_uninitialized = 0, resident_field_stale_refused = 0;
    std::uint64_t resident_field_pair_waves = 0, resident_field_peer_commits = 0, resident_field_peer_revoked = 0;
    std::uint64_t resident_field_local_receipts = 0;
    std::uint64_t resident_field_first_pair_step = 0, resident_field_collections_after_pair = 0;

};

enum class GCMode : std::uint8_t { Auto, Serial, Concurrent };

struct RunLimits {
    // Block evaluations, counting every block entered.
    std::uint64_t max_steps = 100'000'000;
    // Active frames, including the entry frame.
    std::uint32_t max_frames = 10'000;
    // Heap storage after reclaiming unreachable entries: one cell per entry
    // plus one per object field, collection element, and text or bytes byte.
    std::uint64_t max_heap_cells = std::uint64_t{1} << 26;
    // The least number of cells the heap grows by between two soft
    // collections (docs/runtime/NVM.md, "Garbage collection"): the next one
    // is due when the heap has grown past what the last one retained by the
    // larger of this and half of that. A collection costs its live graph,
    // so a small window spends more on marking than it frees. The window
    // never changes output, steps or heap-limit traps: only how often the
    // collector runs and so the reported peak, which counts the garbage no
    // collection had reclaimed. A fleet's members use at most 256, and a run
    // with a heap limit at most an eighth of the limit (256 at least), so
    // that a small limit is not the only place it collects.
    // NEURA_GC_WINDOW=<cells> in the environment replaces it (a debugging aid).
    std::uint64_t soft_heap_window = 32768;
    // Live cells of region entries (NVR 1.7, docs/runtime/NVM.md, "Storage
    // regions"): one per entry plus one per field or element. They are stack
    // cells: they do not count against max_heap_cells.
    std::uint64_t max_stack_cells = std::uint64_t{1} << 24;
    // Tooling only: a run that ends leaves the regions it had open in place
    // for the debugger to inspect, and the execution's end frees them. The
    // result's live stack cells are then those the run ended with.
    bool keep_regions_at_end = false;
    // Reference handles assigned during the run. Handles are never reused.
    std::uint64_t max_handles = std::uint64_t{1} << 32;
    // Count the steps of each function, for `neura run --profile`. Counting
    // does not change execution.
    bool profile = false;
    // Observes every begun reference-tier block, including one that later
    // traps. Tooling coverage supplies this with tier=0, no device, and one
    // parallel worker. It must not mutate or call back into the execution.
    std::function<void(std::uint32_t function, std::uint32_t block)> block_observer{};
    // Evaluates graphs for this run, or nullptr for the reference evaluator.
    // The device must have been created for the image the run executes.
    GraphDevice* graph_device = nullptr;
    // The highest execution tier (docs/runtime/NVM.md, "Execution tiers"):
    // 0 evaluates every graph by reference; 1 also runs proven lifted blocks
    // natively; 2 also runs regions of them without returning to the
    // dispatcher between blocks. The tier never changes what a run does,
    // only its speed. NEURA_TIER=0 or 1 in the environment lowers it for
    // every run. Without a graph device only: a device evaluates the graphs
    // it accepts.
    std::uint8_t tier = 2;
    // Lifted blocks shared by the runs of one image (src/nvm/tier1.hpp), or
    // null for a cache of the run's own, which its parallel items share. It
    // must be for the image the run executes and outlive the run.
    TierCache* tier_cache = nullptr;
    // Whether tier 2 runs its regions as native code (docs/runtime/NVM.md,
    // "Native compilation"): Off runs them on the region interpreter, On
    // compiles them and fails the run at its start when this platform
    // cannot, Auto compiles them where that is enabled by default. Like the
    // tier, it never changes what a run does. Only at tier 2; NEURA_JIT in
    // the environment combines with it (jit::combine).
    jit::Mode jit = jit::Mode::Auto;
    // The wall-time timeline of `--tier-stats` (src/nvm/tier1.hpp), or null:
    // nothing is timed. The run, and parallel items evaluated in order on
    // its thread, move it between categories; it must outlive the run and
    // must not be shared with another thread. It never changes what a run
    // does.
    TierTimes* tier_times = nullptr;
    std::uint64_t max_tasks = 65'536;
    std::uint64_t task_quantum = 1'024;
    // Values buffered in all channels, and overlapping host requests issued
    // and not yet delivered.
    std::uint64_t max_queued_messages = 1'048'576;
    std::uint64_t max_pending_requests = 4'096;
    // The cells of started host requests' answers (NVR 1.14) delivered and
    // not yet released, counted as a take would charge them; 0 means
    // max_heap_cells. An answer that would pass it is marked and its host
    // data dropped at delivery; the owner traps HeapLimit where it observes it.
    std::uint64_t max_held_answer_cells = 0;
    // How each import is served in an image with tasks, by import index:
    // 0 completes before the scheduler continues, 1 overlaps, 2 overlaps
    // and can be cancelled. Null or short: every import is synchronous. It
    // must outlive the run.
    const std::vector<std::uint8_t>* host_modes = nullptr;
    // Worker threads that evaluate the isolated items of a parallel map
    // (docs/lang/Concurrency.md section 12). One evaluates them in order on
    // the scheduler's thread. More may change only wall time and peak
    // process memory.
    std::uint32_t parallel_workers = 1;
    // Which runnable task goes next, or null for the first: the FIFO order
    // of the reference scheduler. Schedule exploration and the replay of a
    // saved schedule supply one. It must outlive the run.
    ScheduleChooser* chooser = nullptr;
    // Receives scheduler events as they happen, or null. It must outlive
    // the run and must not call back into it.
    TaskObserver* observer = nullptr;
    // Where the run writes a task dump when one is requested, or nullptr.
    // It must outlive the run.
    TaskDumpRequest* task_dump = nullptr;
    // When set, receives the task chosen by each scheduling decision, in
    // order: entry N is the task that ran from tick N. It must outlive the
    // run. Tests and tools compare schedules with it.
    std::vector<std::uint64_t>* schedule = nullptr;
    // The shadow-run oracle of NEURA_TIER_CHECK=2 with test hooks, or null.
    // It must outlive the run. It never changes what a run does unless it
    // is told to perturb it.
    TierShadowHooks* tier_shadow = nullptr;
    // Why NEURA_TIER_CHECK=2 cannot check this run, or null: a caller that
    // gives the run inputs the oracle does not pass to its shadow in order
    // (`neura run --record` and `--replay`) says so here, and the run says
    // the oracle is not applied.
    const char* tier_check_off = nullptr;
    // Auto starts serial and promotes only after repeated productive
    // collections. The diagnostic policies below suppress auto placement.
    GCMode gc = GCMode::Serial;
    // Native, opt-in: free eligible storage on a helper after the VM has
    // already reclaimed its handles and cells. The mark/sweep and all VM
    // accounting remain deterministic. No helper for parallel items,
    // fleet members, shadow runs or WebAssembly.
    bool background_heap_release = false;
    // Compare immutable snapshots against the serial collector on a native
    // helper. Never lets the helper decide which entries to reclaim.
    bool verify_background_mark = false;
    // Experimental Tier-0 object/leaf SATB verifier; never controls sweep.
    bool verify_concurrent_object_mark = false;
    // Non-null explicitly enables scalar-pair lookahead on the reference
    // scheduler. The counter storage is exclusive to and outlives the run.
    ScalarPairEvidence* scalar_pair_evidence = nullptr;
    // Null for ordinary execution, v1–v4 and host-only archived profiles.
    ChannelCommitObserver* channel_commit_observer = nullptr;
    // Private reference embedding: permit queries of real pending host
    // requests' structured scope. Not part of the image or trace wire.
    bool host_scope_tracking = false;
    // Internal diagnostic only; do not re-enter the VM from the callback.
    JoinCommitObserver* join_commit_observer = nullptr;
    // Internal bounded v5 reference-authority profile, never used by old
    // trace modes. The stream and its owner must outlive this Execution.
    ObservableStream* observable_stream = nullptr;
    WorkerHeapReadEvidence* worker_heap_read_evidence = nullptr;
    // Internal Tier-0 reference App only. A fresh request authority debits
    // this many logical steps from its structured scope and descendants.
    // The existing cumulative max_steps remains an independent ceiling.
    std::uint64_t scoped_app_request_steps = 0;
    // Image-local ordinal bound by the embedding's typed Receive ABI.
    std::uint32_t scoped_app_receive_import = nvr::absent;
    // Parked-checkpoint policy. Cleanup is part of the original hard cap.
    std::uint64_t scoped_app_cleanup_steps = 0;
    std::uint64_t scoped_app_checkpoint_margin = 0;
    ReferencePairReservationEvidence* reference_pair_reservation = nullptr;
    // Optional independent executable-credit window. A zero count cannot
    // renew; the private owner names every permitted idle Receive lane.
    std::size_t scoped_app_credit_lanes = 0;
    // Null for ordinary execution. Never stages managed operands.
    PreparedSpawnEvidence* prepared_spawn_evidence = nullptr;
    SchedulerExecution scheduler_execution = SchedulerExecution::Reference;
    // Internal only: exercise the real post-primary peer-result refusal.
    bool reject_first_resident_peer_result = false;
    bool reject_first_resident_peer_head = false;
    // Absolute steady-clock deadline for an embedded server request.
    std::int64_t request_deadline = PendingOperation::no_deadline;
    // Optional interrupt word owned by the request until every worker
    // joins. Unlike block_observer, this permits budgeted native execution.
    const std::atomic<bool>* request_cancelled = nullptr;
    // Tests only: what a request's deadline is compared with, in place of
    // the steady clock.
    const std::function<std::int64_t()>* request_clock = nullptr;
    bool interrupted() const noexcept {
        return request_cancelled && request_cancelled->load(std::memory_order_acquire);
    }
    // Low-level reference embeddings retain their scheduler. Ordinary
    // CLI runs and server hosts opt into automatic placement by default.
    SchedulerMode scheduler_mode = SchedulerMode::Reference;
    ParallelSchedulerConfig parallel_config{};
    ParallelTraceRecorder* parallel_trace_recorder = nullptr;
    ParallelTraceReplayer* parallel_trace_replayer = nullptr;
    SchedulerMetrics* scheduler_metrics = nullptr;
    std::shared_ptr<ResourceBudget> resource_budget{};
};

// Resolve Auto once before choosing an engine or trace protocol. Hosts
// with a prepared image may retain the resolved mode and worker count.
void resolve_auto_scheduler(const nvr::Image& image, RunLimits& limits);

// Chooses among the runnable tasks at a scheduling decision
// (docs/lang/Concurrency.md section 14.4). Every choice is a legal schedule:
// the memory model of section 5.4 holds under all of them.
class ScheduleChooser {
public:
    virtual ~ScheduleChooser() = default;
    // `tick` decisions have been made; `runnable` tasks, at least one, can
    // run. Returns the position in the runnable queue of the task to run;
    // zero is the reference scheduler's choice.
    virtual std::size_t choose(std::uint64_t tick, std::size_t runnable) = 0;
};

// One scheduler event (docs/lang/Concurrency.md section 14.2). Every event
// carries the tick at which it happened and the task it concerns.
struct TaskEvent {
    enum class Kind {
        // `other` is the new task; `where` its spawn site.
        Spawn,
        Start,
        // `detail` is the wait reason.
        Park,
        Wake,
        Finish,
        // `other` is the channel's number.
        Send, Receive, Close,
        // `other` is the scope whose cancellation was requested.
        Cancel,
        // `other` is the scope or timer number; `detail` says which.
        DeadlineExpired,
        // `other` is the request's sequence number; `detail` the service.
        HostRequest, HostCompletion
    };
    Kind kind = Kind::Spawn;
    std::uint64_t tick = 0;
    std::uint64_t task = 0;
    std::uint64_t other = 0;
    std::string detail;
    std::string where;
};

class TaskObserver {
public:
    virtual ~TaskObserver() = default;
    virtual void event(const TaskEvent& event) = 0;
};

// What the tasks started at one spawn site did, summed over them
// (`neura run --profile`): the steps they executed and the scheduling
// decisions that passed while they were runnable and waiting for a turn,
// parked on a channel or timer, and parked on a host request.
struct TaskSiteProfile {
    // The spawn site; nvr::absent for the root task.
    std::uint32_t function = nvr::absent;
    std::uint32_t block = nvr::absent;
    std::uint64_t tasks = 0;
    std::uint64_t steps = 0;
    std::uint64_t runnable_ticks = 0;
    std::uint64_t channel_ticks = 0;
    std::uint64_t host_ticks = 0;
};

enum class TaskDumpFormat { Text, Json };

// Asks a running image for a task dump (docs/lang/Concurrency.md section
// 14.1). Setting `requested` is safe from a signal handler. The run takes
// the snapshot at its next scheduling point, hands it to `write`, clears the
// request, and continues: a dump never changes the run.
struct TaskDumpRequest {
    std::atomic<bool> requested{false};
    TaskDumpFormat format = TaskDumpFormat::Text;
    // Also write the full dump when a task traps, before the run ends.
    bool on_trap = false;
    // Receives each dump. The text is empty for an image without tasks.
    std::function<void(const std::string&)> write;
    // Set by the runner's single process-signal adapter only. The handler
    // touches this process-lifetime flag, never an execution or its sink.
    std::atomic_flag* process_signal = nullptr;

    bool waiting() const {
        const auto order = std::memory_order_relaxed;
        return requested.load(order) || (process_signal && process_signal->test(order));
    }

    bool take_requested() {
        const auto order = std::memory_order_relaxed;
        const bool local = requested.load(order) && requested.exchange(false, order);
        const bool signal = process_signal && process_signal->test(order);
        if (signal) process_signal->clear(order);
        return local || signal;
    }
};

enum class TrapKind {
    // A trap exit selected by the program, with its reason code.
    Program,
    // Runtime faults detected by NVM.
    GraphOverflow,
    NonBinaryLane,
    InvalidSelector,
    UninitializedSlot,
    UninitializedField,
    UninitializedGlobal,
    InvalidHandle,
    NilReference,
    InvalidCast,
    ReferenceType,
    IndexOutOfBounds,
    InvalidText,
    InvalidCompletion,
    // Resource limits.
    StepLimit,
    FrameLimit,
    HeapLimit,
    HandleLimit,
    TaskLimit,
    InvalidTaskOperation,
    Deadlock,
    MessageLimit,
    RequestLimit,
    // NVR 1.7 storage regions: the region cells of the run passed
    // RunLimits::max_stack_cells; an access to an entry its region released;
    // a region operation on a token or entry that is not valid here.
    StackLimit,
    ReleasedStorage,
    InvalidRegion,
    // Class hooks (docs/design/Hooks030.md, Recursion): an event equal to an
    // open one; more than nvr::max_hook_events open; a HookLeave with no event
    // of its frame open, or a frame that returns or suspends with one open.
    HookRecursion,
    HookLimit,
    InvalidHook,
};

struct Trap {
    TrapKind kind = TrapKind::Program;
    // Reason code of a program trap.
    std::uint32_t reason = 0;
    // Function and block that were executing, or nvr::absent before entry.
    std::uint32_t function = nvr::absent;
    std::uint32_t block = nvr::absent;
    std::string detail;
    // The calling frames below the trapping one, innermost first, each as
    // its function and the block that made the call.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> callers{};
};

std::string_view describe(TrapKind kind);
// The process status for a run that ends in `trap`. Each class of trap uses
// the status of the POSIX signal its native equivalent raises (128 + n on
// Linux), named by Std.Program.ExitCode: arithmetic 136, bounds, nil and
// uninitialized reads and frame depth 139, explicit failures and failed
// casts 134, invalid dispatch and malformed graphs 132, heap and handle
// exhaustion 137, and the step limit 152.
int exit_status(const Trap& trap);
// A one-line diagnostic for `trap`, with a source location when available.
// Test reports omit internal function and block numbers.
std::string describe(const Trap& trap, const nvr::Image& image, bool include_indices = true);

// The source location of a frame, by one rule for every place that prints
// where a task is: the frame's own block when the source map has it, else
// the block of the nearest calling frame that has one, marked as the
// caller's. A generated function (a value type's ===, hash_code and
// to_string) has no source line of its own. `frames` is innermost first.
struct FrameLocation {
    const nvr::SourceLocation* at = nullptr;
    bool caller = false;
};
FrameLocation frame_location(const nvr::Image& image, std::span<const std::pair<std::uint32_t, std::uint32_t>> frames);
// " at path:line:column", or " called from path:line:column" for a caller's
// line; empty without a location.
std::string location_suffix(const FrameLocation& location);
// frame_location for a trap: its own block, then its callers.
FrameLocation trap_location(const Trap& trap, const nvr::Image& image);

// Evaluates `graph` with the checked arithmetic of graph profile 1. `wires`
// holds the input lanes on entry and every wire on return. Returns the index
// of the first node whose weighted sum overflows signed 64-bit arithmetic,
// or nothing when evaluation succeeds.
std::optional<std::size_t> evaluate_graph(const nvr::Graph& graph, std::vector<std::int64_t>& wires);

// Evaluates the graph by reference and stores wire graph.outputs[k] in
// outputs[k]. Returns the index of the node whose sum overflows, if any.
// The spans must match the graph's lane counts and not alias scratch.
std::optional<std::size_t> evaluate_outputs(const nvr::Graph& graph, std::span<const std::int64_t> inputs,
                                            std::vector<std::int64_t>& scratch, std::span<std::int64_t> outputs);

struct Event {
    // Completed, Trapped, and HostRequest are the events of every image. An
    // image with tasks (docs/lang/Concurrency.md section 10.4) adds three:
    //
    // - HostRequest with `overlapping` set: the task that issued it is
    //   parked. The driver starts the operation, keeps advancing, and
    //   supplies the response later with deliver().
    // - Poll: a scheduling point with overlapping requests pending or a
    //   timer armed. The driver may call deliver() for requests that have
    //   completed, in the order their provider reported them, and
    //   advance_clock() when `timer` is set. It must not block.
    // - Waiting: no task can run until a request completes or the clock
    //   reaches `deadline`. The driver blocks for one of them, then calls
    //   deliver() or advance_clock().
    // - Cancel: the task waiting for request `sequence` was cancelled. The
    //   driver asks the provider to cancel; the provider still answers
    //   exactly once, with the completion or with error 15.
    //
    // A HostRequest with `started` set (NVR 1.14 request-start) leaves its
    // task running: the driver begins an overlapping one and keeps
    // advancing, as for a parked one, and answers one that does not overlap
    // with complete(), which keeps the answer for the task to take.
    enum class Kind { Completed, Trapped, HostRequest, Poll, Waiting, Cancel };

    Kind kind = Kind::Completed;
    bool overlapping = false;
    bool started = false;
    // Poll and Waiting: a timer is armed, and when the earliest one is due
    // on the monotonic clock, in nanoseconds.
    bool timer = false;
    std::int64_t deadline = nvr::no_deadline;
    // Cancel: the request. Poll, Waiting, HostRequest: the scheduling
    // decisions made so far.
    std::uint64_t sequence = 0;
    std::uint64_t tick = 0;
    // HostRequest: the task that issued it; zero in an image without tasks.
    std::uint64_t task = 0;
    // The entry function's int32 result, when completed.
    std::int32_t status = 0;
    // The returned value's slot encoding, when completed: the low bits of a
    // Boolean or integer, or a reference handle.
    std::uint64_t result = 0;
    Trap trap;
    HostRequest request;
};

// One run of a validated image. The run owns its frames, heap, globals, and
// counters; constructing another Execution starts again from the image.
// Read-only debugger data copied between completed graph steps. These are
// runtime values, never evaluated expressions: inspection cannot invoke a
// getter, run a function, initialize a slot, or retain a heap object.
struct DebugValue {
    std::uint32_t type = nvr::absent;
    std::uint64_t bits = 0;
    bool initialized = false;
    std::string text;
    std::size_t children = 0;
    std::uint32_t layout = nvr::absent;
    // Set when `text` shows only the start of a string.
    bool shortened = false;
    // The components of an element of an array or list whose element type is
    // a group of words, in order; empty for any other value.
    std::vector<DebugValue> components{};
};

struct DebugFrame {
    std::uint32_t function = nvr::absent;
    std::uint32_t block = nvr::absent;
    // Slots retain image order; NAME supplies optional source names.
    std::vector<DebugValue> slots;
};

struct DebugThread {
    std::uint64_t id = 0;
    std::string state;
    // Innermost frame first.
    std::vector<DebugFrame> frames;
};

struct DebugPosition {
    std::uint64_t task = 0;
    std::uint32_t function = nvr::absent;
    std::uint32_t block = nvr::absent;
    std::size_t depth = 0;
};

struct DebugSnapshot {
    std::uint64_t current_task = 0;
    std::vector<DebugThread> threads;
    std::vector<DebugValue> globals;
};

namespace tier3 {
struct Program;
}

class Execution {
public:
    // Throws std::invalid_argument when an argument is not valid UTF-8.
    Execution(const nvr::Image& image, std::span<const std::string> arguments, RunLimits limits = {});
    Execution(const nvr::Image&, std::span<const std::string>, RunLimits, ResidentSpawnAuthority&);
    Execution(const nvr::Image&, std::span<const std::string>, RunLimits, ResidentFifoAuthority&);
    ResidentSpawnCut resident_spawn_cut() const;
    // Starts at an explicit entry-signature function (one text array,
    // returning int32). Throws std::invalid_argument for a mismatched
    // signature or an argument that is not valid UTF-8.
    Execution(const nvr::Image& image, std::uint32_t entry, std::span<const std::string> arguments,
              RunLimits limits = {});
    // Starts at `function` instead of the entry point, for embedders and
    // tests. Every parameter must be a Boolean or integer, given in its slot
    // encoding. Throws std::invalid_argument for a mismatched argument list.
    Execution(const nvr::Image& image, std::uint32_t function, std::span<const std::uint64_t> arguments,
              RunLimits limits = {});
    ~Execution();
    Execution(const Execution&) = delete;
    Execution& operator=(const Execution&) = delete;

    // Runs blocks until the run completes, traps, or selects a host call
    // exit. A host request suspends the run until complete() supplies its
    // response. Advancing a finished run returns its final event again.
    Event advance();
    // Stops at the first safe point after `budget` charged steps or at an
    // event. A kernel or joined parallel item is atomic and may charge more
    // than the remaining budget. A host-only yield changes no VM state: the
    // next call goes on exactly where this one stopped. A run with a shadow
    // (NEURA_TIER_CHECK=2) behaves as advance().
    std::optional<Event> advance_slice(std::uint64_t budget);
    std::optional<ResidentScopeStats> resident_scope_stats() const noexcept;
    std::optional<ResidentChannelReceiptStats> resident_channel_receipts() const noexcept;
    std::optional<ResidentNumericPollStats> resident_numeric_poll_stats() const noexcept;
    void attach_resident_copy_window(ResidentCopyWindow& options);
    void attach_resident_independent_pair_probe(ResidentIndependentPairProbe& probe);
    void attach_resident_requeue_probe(ResidentRequeueProbe& probe);
    void attach_resident_ready_send_probe(ResidentReadySendProbe& probe);
    // Internal ReadySend experiment only. Neither default nor public SDK policy.
    void enable_resident_pending_turn(ResidentPendingTurnProbe& probe);
    void enable_resident_detached_turn(ResidentDetachedTurnProbe& probe);

    // Private reference embedding on the owner thread between VM steps.
    // Act only on the exact live task and the scope that spawned it.
    // Cancellation is still cooperative and targets that whole scope.
    bool scoped_host_task_live(std::uint64_t task, std::uint64_t scope) const;
    // The authoritative spawn scope of a normal parked host call.
    // Returns zero if untracked, mismatched, ended, cancelled or a started call.
    std::uint64_t scoped_host_request_scope(std::uint64_t task, std::uint64_t sequence) const;
    bool cancel_scoped_host_task(std::uint64_t task, std::uint64_t scope);
    // Called by the owner just before delivering an admitted Receive.
    // Disabled budgets are a no-op; enabled budgets require one exact
    // live receipt and never replenish an existing scope's allowance.
    bool start_scoped_app_request_budget(std::uint64_t task, std::uint64_t sequence);
    enum class ScopedAppRequestBudget { Granted, Capacity, Invalid };
    ScopedAppRequestBudget reserve_scoped_app_request(std::uint64_t task, std::uint64_t sequence);
    bool scoped_app_soft_budget_enabled() const;
    struct ScopedAppReceive { std::uint64_t task, sequence; };
    struct ScopedAppCredit { std::uint64_t generation, charged, ceiling; };
    static constexpr std::uint64_t max_scoped_app_credit = 65'536;
    // Owner-only, exact parked idle Receives. Raw elapsed grant and live
    // request authority may never increase the independent lifetime limit.
    std::optional<ScopedAppCredit> renew_scoped_app_credit(
        std::uint64_t generation, std::uint64_t credit, std::span<const ScopedAppReceive>);
    // Private, pre-first-request activation at the same quiescent boundary.
    // Leaves all previously charged startup steps and the hard cap intact.
    std::optional<ScopedAppCredit> enable_scoped_app_escrow(
        std::uint64_t generation, std::uint64_t credit, std::uint64_t service_reserve,
        std::span<const ScopedAppReceive>);
    struct ScopedAppEscrowCut { std::uint64_t charged, hard, window, service, reserved, active; };
    std::optional<ScopedAppEscrowCut> scoped_app_escrow_cut() const;
    // Withhold one exact cancellable non-Receive success before commit.
    bool cancel_scoped_app_at_budget_checkpoint(std::uint64_t task, std::uint64_t scope, std::uint64_t sequence);
    bool scoped_host_run_failed() const;

    // The portable checkpoint of an isolated browser image at its first
    // synchronous UI commit. Only the WebAssembly host can consume one.
#ifdef NEURA_WASM_RUNTIME
    void resume_ui(std::string_view bytes);
    void read_tier_counts(struct TierStatistics& stats) const;
    // Non-destructive snapshot at a browser yield. Includes region entries.
    struct Reachable { std::uint64_t handles, cells, text_bytes; };
    Reachable inspect_reachable();
#else
    std::string suspend_ui(std::size_t limit);
#endif
    // Snapshot of scheduler state between block steps: the task tree with
    // each task's spawn site, state, and stack. Empty for a serial image.
    std::string dump_tasks(TaskDumpFormat format = TaskDumpFormat::Text) const;
    // Call only while execution is stopped between steps (or after
    // begin_step and before finish_step). Copies are bounded by the caller's
    // variable window; they never alter program or collector state.
    DebugPosition debug_position() const;
    DebugSnapshot debug_snapshot() const;
    std::vector<DebugValue> debug_children(std::uint32_t type, std::uint64_t handle,
                                           std::size_t start = 0, std::size_t count = 100) const;
    // Tests only: how many kernel arguments were passed as a view into the
    // heap entry instead of a packed copy.
    std::uint64_t debug_kernel_views_in_place() const;
    // Tests only: how many kernel calls took the planned route, and a switch
    // that sends every later call the general way instead.
    std::uint64_t debug_direct_kernel_calls() const;
    void debug_general_kernel_calls();
    // Tests only, before the first advance(): gives every kernel buffer of
    // the serial engine `bytes` bytes of `fill`, as if earlier calls had left
    // them. No result may depend on them.
    void debug_fill_kernel_buffers(std::uint8_t fill, std::size_t bytes);

    // The most tasks that were live at once, counting the root. Zero for a
    // serial image.
    std::uint64_t peak_tasks() const;

    // Tests only (tests/backend/tier3_ir_tests.cpp). The frames of the run,
    // outermost first, as the tier machinery keeps them (return slot and
    // block, and the program a frame returns into); and a native program
    // (src/nvm/tier3.hpp) run from the entry `entry` on the current frames
    // as the dispatcher would run it, with no allowance and no checks of the
    // entry. The ending: the outcome and reason as the numbers of
    // tier3::Outcome and tier3::Reason, the block the run goes on at, and
    // the blocks the activation completed.
    struct Tier3Frame {
        std::uint32_t function = 0;
        std::uint32_t block = 0;
        std::uint32_t return_slot = 0;
        std::uint32_t return_block = 0;
        bool boundary = false;
        const void* called_from = nullptr;
        std::vector<std::uint64_t> slots;
        std::vector<std::uint8_t> initialized;
    };
    struct Tier3Ending {
        unsigned outcome = 0;
        unsigned reason = 0;
        std::uint32_t next_block = 0;
        std::uint64_t blocks = 0;
    };
#ifndef NEURA_WASM_RUNTIME
    std::vector<Tier3Frame> tier3_frames() const;
    Tier3Ending tier3_run(const tier3::Program& program, std::uint32_t entry);
    // Tests only (tests/backend/tier3_heap_tests.cpp): the heap's words
    // (Heap::snapshot) and the executor's live and peak cells and collection
    // threshold, comparable between runs word for word.
    std::vector<std::uint64_t> heap_snapshot() const;
#endif

    struct GraphStep {
        std::uint32_t graph = 0;
        // Valid until the step is finished.
        std::span<const std::int64_t> inputs;
        std::size_t output_count = 0;
    };

    // Start a block, then finish it with its graph outputs or report the
    // reference evaluator's overflow. A begun step must be settled before
    // advancing or beginning another one.
    std::optional<Event> begin_step(GraphStep& step);
    std::optional<Event> finish_step(std::span<const std::int64_t> outputs);
    Event fail_step(std::size_t node);

    // Supplies the response to the pending host request. The value is
    // type-checked against the import; an ill-typed response traps. After a
    // callback ended the run, the response is ignored.
    void complete(const HostCompletion& completion);
    // Supplies the response to the overlapping request `sequence` and makes
    // its task runnable. Valid after a Poll or Waiting event; throws
    // std::logic_error for a request that is not pending.
    void deliver(std::uint64_t sequence, const HostCompletion& completion);
    // Tells the scheduler the monotonic clock reads `now` nanoseconds: every
    // timer and scope deadline at or before it expires, in deadline order.
    // Valid after a Poll or Waiting event. Returns how many expired.
    std::size_t advance_clock(std::int64_t now);
    // Internal diagnostic: copied deadline identity and the actual queue
    // registration, readable even after a refused observable transaction.
    struct ObservableDeadlineDebug {
        std::uint64_t scope, generation;
        std::int64_t deadline;
        bool linked, passed, cancelled;
        bool operator==(const ObservableDeadlineDebug&) const = default;
    };
    std::optional<ObservableDeadlineDebug> observable_deadline_debug() const;
    // Internal diagnostic over the actual receiver queue and registration map.
    struct ObservableReceiverDebug {
        std::uint64_t scope, channel, queue_generation, registered_generation;
        std::size_t queue_position, queue_size, matching_entries;
        bool cancelled, stashed, runnable;
        std::optional<std::uint32_t> completion;
        bool operator==(const ObservableReceiverDebug&) const = default;
    };
    std::optional<ObservableReceiverDebug> observable_receiver_debug(std::uint64_t task) const;
    // Internal sender-first refusal witness; only logical state and scalar bits.
    struct ObservableSenderFirstDebug {
        std::uint64_t queue_generation, registered_generation;
        std::size_t queue_size, queue_position;
        bool sending, stashed, runnable;
        std::optional<std::uint32_t> offer, completion;
        bool operator==(const ObservableSenderFirstDebug&) const = default;
    };
    std::optional<ObservableSenderFirstDebug> observable_sender_first_debug(
        std::uint64_t task, std::uint64_t channel) const;
    struct ObservableHostWaitDebug {
        std::uint64_t scope;
        bool scope_cancelled, cancel_sent, cancellation_queued;
        bool operator==(const ObservableHostWaitDebug&) const = default;
    };
    // Read-only even after cancellation, unlike the actionable App query.
    std::optional<ObservableHostWaitDebug> observable_host_wait_debug(std::uint64_t task, std::uint64_t sequence) const;
    // The scheduling decisions made so far; zero for an image without tasks.
    std::uint64_t tick() const;
    // The most values buffered in channels at once, and the most
    // overlapping requests pending at once.
    std::uint64_t peak_queued_messages() const;
    std::uint64_t peak_pending_requests() const;
    // Per spawn site, in order of first spawn, when RunLimits::profile is
    // set; the root task comes first. Empty for an image without tasks.
    std::vector<TaskSiteProfile> task_profile() const;
    // The source location of a block for task reports: path:line:column
    // from the source map, or the function and block numbers.
    std::string location(std::uint32_t function, std::uint32_t block) const;

    // While a host request is pending, runs the callback `name` `version`
    // (NVR CALB) with `arguments` until it returns, answering the host
    // requests it makes with `host`. Returns its result, or nothing when the
    // run ended during the callback (a trap, a process exit, or an
    // unknown callback); the next advance() then reports how it ended.
    // A host can pass its caller's remaining steps. The callback and its
    // callees spend that allowance as well as the run's existing budget.
    using HostHandler = std::function<HostCompletion(const HostRequest&)>;
    std::optional<HostValue> invoke_callback(std::string_view name, std::uint32_t version,
                                             const std::vector<HostValue>& arguments, const HostHandler& host,
                                             std::optional<std::uint64_t> step_budget = std::nullopt);

    std::uint64_t steps() const;
    std::int64_t request_deadline() const;
    std::uint64_t live_heap_cells() const;
    // The largest live heap size reached so far, in the cells of
    // RunLimits::max_heap_cells.
    std::uint64_t peak_heap_cells() const;
    // Test-only: the collections run so far, and the soft cells the heap
    // limit cleared (NVM.md, soft pointers). Neither is part of the
    // deterministic contract: when a collection runs is runtime policy.
    std::uint64_t collections() const;
    std::uint64_t soft_evictions() const;
    // Test-only: the live size at which the next allocation collects. It
    // never exceeds RunLimits::max_heap_cells.
    std::uint64_t next_collection() const;
    // The live and the largest number of region cells (NVR 1.7); zero for a
    // run that never entered a region.
    std::uint64_t live_stack_cells() const;
    std::uint64_t peak_stack_cells() const;
    // Test-only: the spawned tasks of the run that were not kept from starting
    // with a small frame stack.
    std::uint64_t small_children() const;
    // Test-only: how often the run searched its tasks for the record of the
    // current one, instead of using the record it had kept.
    std::uint64_t task_record_searches() const;
    // Test-only (RunResult::text_allocations): text entries created and
    // payload bytes copied since the constants were loaded.
    std::uint64_t text_allocations() const;
    std::uint64_t text_bytes_copied() const;
    // A live heap entry as the allocator recorded it: its kind (0 object, 1
    // array, 2 list, 3 text, 4 bytes), its layout or type index, and its
    // declared element width in bytes. For tests of the allocator.
    struct HeapEntryWidth {
        std::uint64_t handle = 0;
        std::uint8_t kind = 0;
        std::uint32_t type = 0;
        std::uint8_t width = 0;
    };
    // Every live heap entry, in handle order.
    std::vector<HeapEntryWidth> heap_entry_widths() const;
    // Steps per image function, in function table order, when
    // RunLimits::profile is set; otherwise empty.
    const std::vector<std::uint64_t>& function_steps() const;

private:
    friend class Fleet;
#ifndef NEURA_WASM_RUNTIME
    friend class neura::server::InitializedAppRecord;
    // Read-only private M4 donor capture; never returns a handle, does
    // not alter execution or resume an App continuation.
    static bool checkpoint_plain_i64_pair_layout(const nvr::Image&,std::uint32_t layout);
    std::optional<std::array<std::uint64_t,2>> completed_plain_i64_pair(
        std::uint32_t function,std::uint32_t layout) const;
    static bool checkpoint_plain_i64_tree_layout(const nvr::Image&,std::uint32_t root,std::uint32_t leaf);
    std::optional<std::array<std::uint64_t,3>> completed_plain_i64_tree(
        std::uint32_t function,std::uint32_t root,std::uint32_t leaf) const;
#endif
#ifndef NEURA_WASM_RUNTIME
    friend bool detail::probe_opaque_scalar_frame_window();
    friend struct detail::ResidentHostWaitProbe;
    Execution(const nvr::Image&, std::span<const std::string>, RunLimits, detail::ResidentHostWaitProbe&,
              ResidentFifoAuthority*);
#endif
#ifndef NEURA_WASM_RUNTIME
    friend RunResult run(const nvr::Image&, const Bindings&, std::span<const std::string>, RunLimits, TaskClock*);
    friend class ReusableRunner;
    friend class InPlaceRequests;
#endif

    friend class ReferenceI32FieldAuthority;
    friend class ParallelScheduler;
    friend struct ParallelItem;
    Execution(const nvr::Image&, RunLimits, ReferenceI32FieldAuthority&);

    static void validate_entry_arguments(const nvr::Image& image, std::uint32_t entry,
                                         std::span<const std::string> arguments);
    static void validate_call_arguments(const nvr::Image& image, std::uint32_t function,
                                        std::span<const std::uint64_t> arguments);
    // The sum can exceed an individual member's uint64_t limit. Keep the
    // carry so an over-limit fleet can become eligible after reclamation.
    struct FleetHeapCells {
        void add(std::uint64_t cells) {
            low += cells;
            high += low < cells;
        }
        void subtract(std::uint64_t cells) {
            high -= low < cells;
            low -= cells;
        }
        bool below(std::uint64_t limit) const { return high == 0 && low < limit; }

        std::uint64_t low = 0;
        std::uint64_t high = 0;
    };
    void initialize(FleetHeapCells& heap);
    std::optional<Event> step_with_scratch(std::vector<std::int64_t>& scratch);
    std::optional<Event> begin_prepared_step(std::uint32_t& graph);
    std::optional<Event> finish_prepared_reference_step(std::vector<std::int64_t>& scratch);
    std::span<const std::int64_t> prepared_inputs();
    struct ReferenceRounds {
        std::optional<Event> event;
        std::uint64_t count = 0;
    };
    // Complete only single-frame regions. Stop before any event, trap,
    // call, allocation or change to the fleet's live heap cell count.
    std::uint64_t advance_fleet_regions(std::uint64_t limit);
    ReferenceRounds advance_reference_rounds(std::vector<std::int64_t>& scratch, std::uint64_t limit);

    class State;
    std::unique_ptr<State> state_;
};

struct RunResult {
    bool completed = false;
    // What the program returned. Only a completed run has it, and the engines
    // leave different values here after a trap: exit_status(trap) is the
    // status of a run that trapped.
    std::int32_t status = 0;
    Trap trap;
    std::uint64_t steps = 0;
    std::uint64_t host_requests = 0;
    std::uint64_t peak_heap_cells = 0;
    // Steps per image function when RunLimits::profile is set.
    std::vector<std::uint64_t> function_steps{};
    // The most tasks live at once; zero for an image without tasks.
    std::uint64_t peak_tasks = 0;
    std::uint64_t peak_queued_messages = 0;
    std::uint64_t peak_pending_requests = 0;
    // Per spawn site when RunLimits::profile is set, with each site's
    // location resolved.
    std::vector<TaskSiteProfile> task_profile{};
    std::vector<std::string> task_profile_sites{};
    // The most region cells live at once (NVR 1.7).
    std::uint64_t peak_stack_cells = 0;
    // The region cells still live when the run ended: zero, since a run
    // releases every region it leaves open, on a trap too.
    std::uint64_t live_stack_cells = 0;
    // Test-only: the text and bytes entries the run created after loading
    // the image's constants, and the payload bytes copied into them
    // (Heap::text_counters). No output shows them.
    std::uint64_t text_allocations = 0;
    std::uint64_t text_bytes_copied = 0;
};

// The monotonic clock a driver gives the scheduler's timers and deadlines
// (docs/lang/Concurrency.md section 7). It is the clock of
// neura.clock.monotonic, in nanoseconds.
class TaskClock {
public:
    virtual ~TaskClock() = default;
    virtual std::int64_t now() = 0;
    // Returns once the clock reads at least `deadline`.
    virtual void wait_until(std::int64_t deadline) = 0;
    // Whether time passes only when wait_until moves it (virtual time, which
    // never blocks). A driver then checks descriptors without blocking and
    // moves the clock to the earliest deadline instead of sleeping.
    virtual bool virtual_time() const { return false; }
};

#ifndef NEURA_WASM_RUNTIME
// The host's steady clock; wait_until sleeps.
class SteadyTaskClock final : public TaskClock {
public:
    std::int64_t now() override;
    void wait_until(std::int64_t deadline) override;
};

// Runs `image` to completion, issuing each host request to its bound service.
// A service answers at once, except that in an image with tasks a service
// that overlaps (HostService::overlapping) is started without blocking, and
// the other tasks run until it can complete (src/nvm/driver.hpp). Timers and
// deadlines of an image with tasks follow `clock`, or the steady clock when
// it is null. An image without tasks is served exactly as before: every
// request is answered before the run continues.
RunResult run(const nvr::Image& image, const Bindings& bindings, std::span<const std::string> arguments,
              RunLimits limits = {}, TaskClock* clock = nullptr);

// Reuses an Execution across clean requests on the same image with empty
// arguments, resetting all mutable heap, global, frame, scheduler and
// accounting state above the immutable image-constant baseline between runs.
// An image with tasks is driven as run() drives it, by the reference scheduler.
// Any trap, collection, identity hash, region/free/alias op, or ineligible
// configuration discards the cached Execution so the next run starts fresh.
class ReusableRunner {
public:
    ReusableRunner();
    ~ReusableRunner();
    ReusableRunner(ReusableRunner&&) noexcept;
    ReusableRunner& operator=(ReusableRunner&&) noexcept;
    ReusableRunner(const ReusableRunner&) = delete;
    ReusableRunner& operator=(const ReusableRunner&) = delete;

    RunResult run(const nvr::Image& image, const Bindings& bindings, RunLimits limits = {},
                  TaskClock* clock = nullptr);
    void reset() noexcept;

    // Test-only: what the kept state holds between requests; zero without one.
    struct Held {
        std::uint64_t handles = 0;         // the last handle in use
        std::uint64_t static_handles = 0;  // the entries of the static region
        std::uint64_t regions = 0;         // the regions its last run entered
        std::uint64_t released = 0;        // the ranges of handles they released
    };
    Held held() const;
    // Test-only: Heap::check() of the kept state; empty without one.
    std::string check_held() const;
    // Test-only: starts the scheduler of the kept state over, as the next run
    // does, and names the members that differed from those of a new one
    // before and after. It then changes each member by itself and starts over
    // again; the second text also names those that stayed changed. Both are
    // empty without a kept state with tasks.
    std::pair<std::string, std::string> check_start_over();

private:
    struct Cached;
    std::unique_ptr<Cached> cached_;
};
#endif

} // namespace neura::nvm
