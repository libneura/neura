#pragma once

#include "observable_stream.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace neura::nvm { class HostService; }

namespace neura::nvm::parallel_trace {

// Experimental internal v5 envelope. No CLI support, scheduler integration,
// provider dispatch, or semantic replay. A compatible caller supplies stable
// identities and validates operations before committing.
enum class Kind : std::uint8_t { spawn = 1, wait, resolve, shared, intent, answer, terminal, limit, scheduler, channel_commit, select_commit, scoped_receipt, join_commit, channel_claim, observable_commit };
// Stable site codes within Kind::scheduler; VM observer enum values,
// source positions, and diagnostic strings are intentionally not on wire.
enum class SchedulerEvent : std::uint8_t {
    spawn = 1, start = 2, park = 3, wake = 4, finish = 5, cancel_scope = 6, deadline = 7,
};
enum class ChannelEvent : std::uint8_t {
    buffered_send = 1, buffered_receive = 2, handoff_send = 3, handoff_receive = 4,
    cancelled_send = 5, cancelled_receive = 6,
};
// Private signed i32 plain join profile. The operation's task is the
// receiving parent, object its completed child, site the spawning scope,
// occurrence the profile's logical event ordinal, input the scheduler tick.
enum class JoinEvent : std::uint8_t { parked = 1, immediate };
// Ordinary i32 handoff precondition, distinct from post-commit channel
// records: task=sender, site=receiver arrival tick, occurrence=archive
// ordinal, object=channel, input=(turn tick << 32) | receiver id.

// Internal shared-heap App profile. Object is the actual VM owning scope,
// task is the issuer, occurrence is the VM host sequence, input is the
// logical request ordinal, result packs tick and typed outcome.
enum class ScopedCall : std::uint8_t { assign = 1, permit = 2, respond = 3 };
enum class ReceiptStage : std::uint8_t { issued = 0, delivered, deadline, cancelled, retired };
enum class ReceiptResult : std::uint8_t { none = 0, response = 1, timeout = 2, cancelled = 3 };
enum class State { open, complete, incomplete };

// The caller computes this identity from the canonical execution manifest
// (image, runtime, libraries and providers, initial state, effective limits,
// recording policy and ABI). Worker count is provenance, not compatibility.
using Manifest = std::array<std::uint8_t, 32>;

struct Operation {
    std::uint64_t task;        // Stable logical ID, not task slot or worker.
    std::uint64_t site;
    std::uint64_t occurrence;  // Preserved by the migrating continuation.
    std::uint64_t object;
    std::uint64_t input;
    std::uint64_t result;
    Kind kind;
    std::uint8_t phase;
    bool operator==(const Operation&) const = default;
};

struct Event {
    std::uint64_t sequence;    // Depends on every earlier committed event.
    Operation operation;
    bool operator==(const Event&) const = default;
};

struct Capture {
    Manifest manifest;
    std::vector<Event> events;
    std::uint64_t outcome;
};

class InvalidCapture : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// In-memory only. Limits include outstanding reservations. On saturation,
// reserve() returns nullopt and the caller may retry outside scheduler locks
// or irrevocably mark the capture incomplete. Never run unrecorded operations
// and then present the trace as complete. Destroying the wrapper retires any
// open capture; outstanding tickets retain storage but cannot commit afterward.
// Destroy tickets outside scheduler locks so final storage reclamation is off-path.
class Journal {
    struct Storage {
        Storage(Manifest manifest, std::size_t capacity) : manifest_(manifest), events_(capacity) {}
        Manifest manifest_;
        std::vector<Event> events_;
        mutable std::mutex mutex_;
        std::size_t reserved_ = 0;
        std::size_t committed_ = 0;
        std::uint64_t outcome_ = 0;
        State state_ = State::open;
    };

public:
    class Ticket {
    public:
        Ticket(Ticket&& other) noexcept
            : owner_(std::move(other.owner_)), active_(std::exchange(other.active_, false)) {}
        Ticket& operator=(Ticket&&) = delete;
        Ticket(const Ticket&) = delete;
        ~Ticket();

        // Caller already holds run -> affected objects -> affected queues.
        // This takes only the leaf journal mutex; publish must not acquire
        // further locks, allocate, block or perform external effects. It
        // publishes an already prepared transition and returns its record.
        // A rejected commit never invokes publish.
        template<typename Publish>
            requires std::is_nothrow_invocable_r_v<Operation, Publish>
        bool commit(Publish&& publish) {
            if (!active_) return false;
            auto& journal = *owner_;
            const std::lock_guard lock(journal.mutex_);
            active_ = false;
            --journal.reserved_;
            if (journal.state_ != State::open) return false;
            const auto sequence = journal.committed_;
            journal.events_[sequence] = {sequence, std::invoke(std::forward<Publish>(publish))};
            ++journal.committed_;
            return true;
        }

    private:
        friend class Journal;
        explicit Ticket(const std::shared_ptr<Storage>& owner) noexcept : owner_(owner) {}
        std::shared_ptr<Storage> owner_;
        bool active_ = true;
    };

    // Canonical known shared rows only. No provider intent/answer, callbacks,
    // waits or allocation under the journal mutex. Tickets reserve capacity,
    // not sequence. The one scheduler authority must finish revalidation
    // while it can still revoke all native loans, then commit these rows
    // before releasing an irrevocable, already-armed no-fail effect grant.
    static constexpr std::size_t max_shared_batch = 64;
    class SharedBatch {
    public:
        SharedBatch(SharedBatch&& other) noexcept
            : owner_(std::move(other.owner_)), size_(std::exchange(other.size_, 0)) {}
        SharedBatch& operator=(SharedBatch&&) = delete;
        SharedBatch(const SharedBatch&) = delete;
        ~SharedBatch();

        // A wrong span gives no partial commit and retains the reservation.
        // A closed journal consumes the reservation without writing anything.
        bool commit(std::span<const Operation> exact_rows);

    private:
        friend class Journal;
        SharedBatch(const std::shared_ptr<Storage>& storage, std::size_t size) noexcept
            : owner_(storage), size_(size) {}
        std::shared_ptr<Storage> owner_;
        std::size_t size_;
    };

    Journal(Manifest manifest, std::size_t capacity);
    Journal(const Journal&) = delete;
    Journal& operator=(const Journal&) = delete;
    ~Journal();
    std::optional<Ticket> reserve();
    [[nodiscard]] std::optional<SharedBatch> reserve_shared_batch(std::size_t count);
    [[nodiscard]] bool finish(std::uint64_t outcome);
    void mark_incomplete();
    [[nodiscard]] State state() const;

    // Call outside scheduler locks. Only completed captures are exportable.
    [[nodiscard]] std::vector<std::uint8_t> encode() const;

private:
    const std::shared_ptr<Storage> storage_;
};

// Decode bounded, complete, contiguous fixed-size records. This checks the
// envelope, not the legality of any operation. No services are available here.
Capture decode(std::span<const std::uint8_t> bytes, const Manifest& expected, std::size_t max_events);

struct EventKey {
    std::uint64_t task;
    std::uint64_t site;
    std::uint64_t occurrence;
    std::uint64_t object;
    Kind kind;
    std::uint8_t phase;
    bool operator==(const EventKey&) const = default;
};

enum class GateStatus {
    ready, committed, parked, identity_mismatch, input_mismatch, result_mismatch,
    illegal_observation, unconsumed_events, unexpected_event, outcome_mismatch, stalled, complete,
};

struct GateDecision {
    GateStatus status;
    std::uint64_t sequence;
    std::optional<EventKey> expected;
    std::optional<EventKey> attempted;
    // Present only after a validated virtual answer has committed.
    std::optional<std::uint64_t> observation;
};

// Single-caller oracle for a bounded complete capture. An owning execution
// must serialize access and keep task/queue synchronization outside this
// gate. No lock, I/O, real provider or worker wait occurs here.
class Gate {
public:
    Gate(std::span<const std::uint8_t> bytes, const Manifest& manifest, std::size_t max_events);
    Gate(const Gate&) = delete;
    Gate& operator=(const Gate&) = delete;
    [[nodiscard]] GateDecision inspect() const;
    // Compute and verify a candidate without mutating observable state.
    // Publish it only on committed, inside the caller's transition transaction.
    [[nodiscard]] GateDecision commit(const Operation& operation);
    // Check a fixed, already-selected shared effect group before publication.
    // No partial cursor advance on any mismatch, including a different task;
    // unlike commit(), a known canonical group cannot park on a foreign head.
    [[nodiscard]] GateDecision commit_shared_batch(std::span<const Operation> exact_rows);

    // For an already eligible virtual response, validate its representation
    // and legality against caller-owned pending/lifetime state before returning
    // the recorded value. The predicate must not mutate state or perform I/O.
    using ValidateAnswer = bool (*)(std::uint64_t, const void*) noexcept;
    [[nodiscard]] GateDecision observe(const Operation& attempt, ValidateAnswer validate, const void* context);

    // Called only when no computation can advance and the caller knows which
    // logical tasks could supply events. No host timeout decides replay order.
    [[nodiscard]] GateDecision check_progress(std::span<const std::uint64_t> event_sources);
    [[nodiscard]] GateDecision finish(std::uint64_t outcome);

private:
    friend class ObservableChannelStream;
    friend class ResidentReceiptTable;
    // A specialized admission may check the already-decoded complete
    // archive and hand over the same owned bytes, without a second decode.
    explicit Gate(Capture admitted) : capture_(std::move(admitted)) {}
    [[nodiscard]] const Operation* next_operation(std::size_t offset = 0) const noexcept;
    GateDecision compare(const Operation& operation);
    GateDecision fail(GateDecision decision, GateStatus status);
    GateDecision advance(GateDecision decision);

    const Capture capture_;
    std::size_t cursor_ = 0;
    std::optional<GateDecision> terminal_;
};

// Bounded experimental bridge for the strict VM channel protocol.
// Neither this interface nor the codec creates providers or an independent
// scheduler. The same owner invokes it in order for one Execution only.
class AsyncHostTranscript;

class ObservableChannelStream final : public ObservableStream {
public:
    enum class Policy { ChannelsOnly, ScopedDeadline, ScopedCancelBatch, ClockCheckpoint, ScopedAsyncCheckpoint, ScopedCancellableAsyncCheckpoint, ResidentChannels, SenderFirstV1 };
    ObservableChannelStream(Manifest manifest, std::size_t capacity, Policy policy = Policy::ChannelsOnly);
    // This overload is capture-only; replay never receives a capability.
    ObservableChannelStream(Manifest manifest, std::size_t capacity, HostService& clock);
    ObservableChannelStream(std::span<const std::uint8_t> capture, Manifest manifest, std::size_t capacity,
                            Policy policy = Policy::ChannelsOnly);

    ~ObservableChannelStream() override;
    AsyncHostTranscript& async_host();
    void attach() override;
    void prepare_batch(std::span<const ObservableEvent>) override;
    [[nodiscard]] bool allows_resident_scalar() const noexcept override { return policy_ == Policy::ResidentChannels; }
    [[nodiscard]] bool allows_scope_deadline() const noexcept override { return policy_ == Policy::ScopedDeadline || allows_clock_checkpoint() || allows_async_checkpoint(); }
    [[nodiscard]] bool allows_scope_cancel_batch() const noexcept override { return policy_ == Policy::ScopedCancelBatch || allows_clock_checkpoint(); }
    [[nodiscard]] bool allows_clock_checkpoint() const noexcept override { return policy_ == Policy::ClockCheckpoint; }
    std::uint64_t prepare_clock(const HostRequest&, std::uint64_t task, std::uint64_t tick) override;
    [[nodiscard]] bool allows_async_checkpoint() const noexcept override {
        return policy_ == Policy::ScopedAsyncCheckpoint || allows_cancellable_async_checkpoint();
    }
    [[nodiscard]] bool allows_cancellable_async_checkpoint() const noexcept override {
        return policy_ == Policy::ScopedCancellableAsyncCheckpoint;
    }
    bool describe_host_cancel_choice(std::uint64_t task, std::uint64_t scope, std::uint64_t seq,
                                     std::uint64_t tick, std::uint64_t sample, ObservableEvent&) const noexcept override;
    void route_observable_host_cancel(std::uint64_t sequence, std::uint64_t tick) override;
    [[nodiscard]] bool has_prepared_async_completion() const noexcept override;
    [[nodiscard]] bool checks_async_completion(std::uint64_t task, std::uint64_t scope, std::uint64_t sequence,
                                               std::uint64_t tick) const noexcept override;
    [[nodiscard]] std::uint64_t prepared_async_sample() const noexcept override;
    [[nodiscard]] bool prepared_async_cancelled() const noexcept override;
    void publish_async_completion() override;
    void published() override;
    void complete(std::uint32_t status) override;
    void abandon() noexcept override;
    [[nodiscard]] bool failed() const noexcept override { return state_ == State::incomplete; }
    [[nodiscard]] bool allows_sender_first() const noexcept override { return policy_ == Policy::SenderFirstV1; }

    [[nodiscard]] State state() const { return state_; }
    [[nodiscard]] std::vector<std::uint8_t> encode() const;

private:
    friend class AsyncHostTranscript;
    [[noreturn]] void fail(const char*);
    std::optional<Journal> journal_;
    std::optional<Gate> gate_;
    std::array<std::optional<Journal::Ticket>, observable_scope_wait_limit + 1> credits_;
    std::array<Operation, observable_scope_wait_limit + 1> pending_{};
    std::size_t pending_count_ = 0;
    const Policy policy_;
    HostService* clock_ = nullptr;
    State state_ = State::open;
    bool attached_ = false;
    std::uint64_t mixed_scope_sample_ = 0;
    bool sender_first_exchanged_ = false;
    std::unique_ptr<AsyncHostTranscript> async_;
};

} // namespace neura::nvm::parallel_trace
