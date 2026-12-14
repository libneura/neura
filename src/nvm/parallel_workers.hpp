#pragma once

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace neura::nvm {

// Internal scheduler substrate, not an execution mode. The caller owns the
// worker threads and task payloads. Use one thread per worker index and join
// those threads, and quiesce all producers, before destroying the coordinator.
class ParallelWorkers {
public:
    struct Task {
        std::size_t slot;
        std::uint64_t generation;
        std::uint64_t payload;
        std::uint64_t incarnation;
        bool operator==(const Task&) const = default;
    };

    struct Wait {
        Task task;
        std::uint64_t operation;
    };

    // Stable task identity plus this one execution tenure. Previous owners
    // cannot publish or complete a continuation after it was handed back,
    // even if the same native worker later reacquires the same Task.
    class Claim {
    public:
        const Task& task() const { return task_; }
        bool initial_tenure() const { return tenure_ == 1; }
        bool operator==(const Claim&) const = default;
        bool immediately_after(const Claim& prior) const {
            return task_ == prior.task_ && tenure_ > prior.tenure_ && tenure_ - prior.tenure_ == 1;
        }

    private:
        friend class ParallelWorkers;
        Claim(Task task, std::uint64_t tenure) : task_(task), tenure_(tenure) {}
        Task task_;
        std::uint64_t tenure_;
    };

    // A wait capability for exactly one operation of one strict claim.
    // It may reach an external producer, but conveys no frame access.
    class ClaimWait {
    public:
        const Task& task() const { return claim_.task(); }
        bool operator==(const ClaimWait&) const = default;

    private:
        friend class ParallelWorkers;
        ClaimWait(Claim claim, std::uint64_t operation) : claim_(claim), operation_(operation) {}
        Claim claim_;
        std::uint64_t operation_;
    };

    // A coordinator chooses one ownership API for its whole lifetime.
    // Claims may resume after a yield; an untagged Task must never authorize
    // work on such a coordinator, including after same-worker reacquisition.
    enum class Ownership : std::uint8_t { LegacyTasks, StrictClaims };

    // Capacity bounds all live slots, including parked and running work.
    ParallelWorkers(std::size_t workers, std::size_t capacity,
                    Ownership ownership = Ownership::LegacyTasks);
    ~ParallelWorkers();

    // External work is queued FIFO. A legacy running worker may submit
    // locally; strict workers can only yield their own existing Claim.
    // The caller publishes the payload (identified by a caller-owned ID)
    // before submission; another worker may take it before submit returns.
    std::optional<Task> submit(std::uint64_t payload);
    std::optional<Task> submit_local(std::size_t worker, std::uint64_t payload);

    // Returns no task once stopped. Using the other ownership API throws
    // without dequeueing. A worker may not take again before it has relinquished
    // its previous task. A concurrent take on the same index
    // is rejected even when the first caller has not yet claimed a task.
    // All worker indices are zero-based.
    std::optional<Task> take(std::size_t worker);
    std::optional<Claim> take_claim(std::size_t worker);
    // Strict, nonblocking acquisition with the same bounded locality and
    // stealing policy. An empty queue leaves the worker with no ownership.
    std::optional<Claim> try_take_claim(std::size_t worker);
    // Claim only this exact shared FIFO head, never local or peer work.
    // Once the caller has prepared every other reversible reservation, it
    // can attempt this final commit. A mismatch, unavailable worker, stale
    // ticket or stopped coordinator changes neither queues nor ownership.
    // Success starts a normal strict tenure without changing locality debt.
    // A Task identifies a logical admission, not a snapshot of its payload;
    // the caller retains responsibility for canonical continuation versioning.
    std::optional<Claim> try_take_exact_injection_claim(std::size_t worker, Task expected);
    static constexpr std::size_t max_exact_injection_prefix = 8;
    struct InjectionRequest {
        std::size_t worker;
        Task task;
        // Omit only for a never-acquired admission. Otherwise the exact
        // preceding strict tenure is required even if identities/slot match.
        std::optional<Claim> previous;
    };

    // Acquire a nonempty exact FIFO prefix in order, in one transaction.
    // Requests and empty output slots are caller-owned and remain unchanged
    // on any refusal. Successful outputs are native ownership, not permission
    // to publish VM effects, roots, or any user's logical scheduling event.
    bool try_take_exact_injection_prefix(std::span<const InjectionRequest> requests,
                                         std::span<std::optional<Claim>> claims);
    struct InjectionGrant {
        std::size_t worker;
        Claim claim;
        bool operator==(const InjectionGrant&) const = default;
    };

    class InjectionBatch {
    public:
        bool operator==(const InjectionBatch&) const = default;

    private:
        friend class ParallelWorkers;
        InjectionBatch(std::uint64_t incarnation, std::uint64_t serial) : incarnation_(incarnation), serial_(serial) {}
        std::uint64_t incarnation_;
        std::uint64_t serial_;
    };

    // A reversible prefix issues exact physical claims but fences all new
    // takes/steals until the unspent suffix has been resolved. One batch per
    // coordinator; the authority must settle it, or stop and drain. Unspent
    // claims may read caller-owned immutable continuation state but cannot
    // yield, complete, or arm a wait. Other owners and producers may append.
    // An optional incumbent must be the exact running ordinary owner.
    std::optional<InjectionBatch> reserve_exact_injection_prefix(
        std::span<const InjectionRequest> requests, std::span<std::optional<InjectionGrant>> grants,
        std::optional<InjectionGrant> incumbent = std::nullopt);

    // Release the restriction on precisely the next exact grant after the
    // incumbent or previous authorized grant relinquished native ownership.
    // This does NOT certify the relinquishment kind or authorize VM effects.
    bool authorize_exact_injection_front(const InjectionBatch& batch, const InjectionGrant& grant);

    // Return the ENTIRE remaining ordered suffix to the shared FIFO head,
    // keeping issued tenures consumed. The caller must first restore its
    // suspended frames/roots, cease all reads by these owners and retain
    // these grants as the predecessor tickets for subsequent reacquisition.
    // Refusals perform no writes. stop() invalidates the batch and allows
    // exact held claims to complete instead of publishing runnable work.
    bool restore_exact_injection_suffix(const InjectionBatch& batch, std::span<const InjectionGrant> suffix);

    // Take only the specified peer's local head; does not wait for work
    // and never consumes injection or the caller's own local queue.
    std::optional<Claim> try_steal_claim(std::size_t worker, std::size_t peer);
    bool complete(std::size_t worker, Task task);
    bool complete_claim(std::size_t worker, Claim claim);
    bool owns_claim(std::size_t worker, const Claim& claim);

    // Put the *same* task at the tail of its former owner's local queue.
    // This neither allocates a new logical job nor consumes extra capacity.
    // On success the old owner must not access the continuation again.
    bool yield_local(std::size_t worker, Claim claim);
    // Same release protocol, using the shared FIFO tail instead of locality.
    bool yield_global(std::size_t worker, Claim claim);

    // Legacy ownership only. First arm a wait while still running.
    // A notification can be retained but
    // cannot enqueue the task until its worker commits the park. Do not touch
    // the task's execution state after a successful commit.
    std::optional<Wait> arm_wait(std::size_t worker, Task task);
    bool commit_park(std::size_t worker, Wait wait);
    bool notify(Wait wait);

    // Strict two-phase wait. Arm while the Claim still owns live frames.
    // Publish the continuation (including roots) before committing the park;
    // once commit succeeds, any worker may obtain a fresh Claim immediately.
    // A signal while Parking is retained; it does not transfer custody.
    enum class WaitQueue : std::uint8_t { Local, Injection };
    std::optional<ClaimWait> arm_claim_wait(std::size_t worker, Claim claim,
                                            WaitQueue queue = WaitQueue::Local);
    bool commit_claim_park(std::size_t worker, Claim claim, ClaimWait wait);

    // One lexical construction-thread permit for an exact Running claim.
    // Reserve pins the owner and consumes a unique operation identity, but
    // neither parks it nor exposes a ClaimWait. Seal must succeed before
    // publishing any guest continuation/root/FIFO change. After seal there
    // is one exact no-grow commit, including terminal suppression after stop.
    enum class ParkPublication { Refused, Parked, Runnable, ReleasedByStop };
    class ParkReservation {
    public:
        ParkReservation(const ParkReservation&) = delete;
        ParkReservation& operator=(const ParkReservation&) = delete;
        ParkReservation(ParkReservation&& other) noexcept;
        ParkReservation& operator=(ParkReservation&&) = delete;
        ~ParkReservation();

        // A notification after seal may latch but cannot make the task
        // runnable before the caller's suspended state has been published.
        std::optional<ClaimWait> seal() noexcept;
        ParkPublication commit() noexcept;
        // Certifies that no guest suspension or registration was published.
        // Refuses once an early signal won. A sealed scope must be settled
        // explicitly; only an open reservation aborts on destruction.
        bool abort_before_suspend() noexcept;

    private:
        friend class ParallelWorkers;
        explicit ParkReservation(ParallelWorkers& owner) noexcept : owner_(&owner) {}
        ParallelWorkers* owner_;
    };

    // Workers must have returned independent execution access to the caller
    // before reservation; the coordinator does not infer VM/heap custody.
    std::optional<ParkReservation> reserve_claim_park(std::size_t worker, Claim claim,
                                                      WaitQueue queue = WaitQueue::Injection);

    // The caller's canonical operation authority arbitrates and publishes the
    // result before signaling (never use these methods to commit a language
    // effect). Cancellation is a cooperative resumption, not frame teardown
    // or proof that external work stopped. First signal wins; both use the
    // same bounded transition. A terminal owner may retire an armed task via
    // complete_claim after disarming its caller-owned registrations.
    bool notify_claim(ClaimWait wait);
    bool can_notify_parked_claim(ClaimWait wait);
    bool cancel_claim_wait(ClaimWait wait);

    // Unlike can_notify+notify, an open permit excludes every competing
    // signal of this exact already-parked operation. No frame/result access.
    // One permit per coordinator, owned by its construction thread; it must
    // be settled before destroying the coordinator. Only seal authorizes a
    // caller to cross its separately proved, no-fail effect boundary.
    enum class WakePublication { Refused, Runnable, SuppressedByStop };
    class WakeReservation {
    public:
        WakeReservation(const WakeReservation&) = delete;
        WakeReservation& operator=(const WakeReservation&) = delete;
        WakeReservation(WakeReservation&& other) noexcept;
        WakeReservation& operator=(WakeReservation&&) = delete;
        ~WakeReservation();

        bool seal() noexcept;
        WakePublication publish() noexcept;
        // Explicitly certify no effect was published. An open permit also
        // aborts on destruction; dropping a sealed permit without settlement
        // fails closed because it could have passed the effect boundary.
        bool abort_before_effect() noexcept;

    private:
        friend class ParallelWorkers;
        explicit WakeReservation(ParallelWorkers& owner) noexcept : owner_(&owner) {}
        ParallelWorkers* owner_;
    };

    std::optional<WakeReservation> reserve_parked_wake(ClaimWait wait);

    // Terminal stop, not graceful drain: close admission, discard queued and
    // parked tickets, and wake idle workers. In-flight workers may complete
    // their tickets, or release them by committing an already armed wait.
    // An open wake permit is revoked by stop. A sealed permit pins its
    // parked slot until authority settlement, but never enqueues after stop;
    // wait for that settlement before freeing its payload. Stop before a
    // park seal leaves the running owner to abandon the permit and complete;
    // after seal, commit releases the in-flight slot without new readiness.
    // Payload teardown and external resource cancellation belong to the caller.
    void stop();

private:
    static constexpr auto empty = std::numeric_limits<std::size_t>::max();
    static constexpr unsigned max_local_streak = 8;
    enum class State { Free, Runnable, Running, Parking, Parked };
    struct Slot {
        State state = State::Free;
        std::uint64_t generation = 0;
        std::uint64_t payload = 0;
        std::uint64_t operation = 0;
        std::uint64_t tenure = 0;
        std::size_t next = empty;
        std::size_t worker = empty;
        bool notified = false;
        bool unspent_prefix = false;
        WaitQueue wait_queue = WaitQueue::Local;
    };
    struct Queue {
        std::size_t head = empty;
        std::size_t tail = empty;
    };
    struct Worker {
        Queue local;
        std::size_t current = empty;
        std::size_t victim = 0;
        unsigned local_streak = 0;
        bool taking = false;
    };

    // The same mutex protects admission, queue membership, ownership, wait
    // state and worker sleep. There are no callbacks or allocation under it.
    std::mutex mutex_;
    std::condition_variable ready_;
    const std::uint64_t incarnation_;
    const Ownership ownership_;
    const std::uint64_t wake_authority_;
    std::optional<ClaimWait> reserved_wake_;
    bool wake_sealed_ = false;
    struct ParkPlan {
        ClaimWait wait;
        std::size_t worker;
        WaitQueue queue, prior_queue;
        std::uint64_t prior_operation;
        bool prior_notified, sealed = false;
    };
    std::optional<ParkPlan> reserved_park_;
    std::vector<Slot> slots_;
    std::vector<Worker> workers_;
    std::vector<std::size_t> free_;
    Queue injection_;
    std::size_t runnable_ = 0;
    std::uint64_t serial_ = 0;
    bool stopped_ = false;

    std::uint64_t batch_serial_ = 0;
    std::array<std::optional<InjectionGrant>, max_exact_injection_prefix> batch_grants_;
    std::optional<InjectionGrant> batch_predecessor_;
    std::size_t batch_front_ = 0, batch_size_ = 0;
    bool batch_pending() const { return batch_front_ != batch_size_; }
    bool batch_matches(const InjectionBatch& batch) const;
    bool batch_owns(const InjectionGrant& grant) const;
    bool validate_injection_prefix(std::span<const InjectionRequest> requests, bool reversible) const;
    void clear_batch() noexcept;

    void push(Queue& queue, std::size_t slot);
    std::size_t pop(Queue& queue);
    std::optional<Task> admit(Queue& queue, std::uint64_t payload);
    void release(std::size_t slot);
    Task ticket(std::size_t slot) const;
    std::optional<Claim> take_owned(std::size_t worker, bool block = true);
    Claim claim_popped(std::size_t worker, std::size_t slot);
    bool valid(Task task) const;
    bool owned(std::size_t worker, Task task) const;
    bool owned(std::size_t worker, Claim claim) const;
    bool complete_owned(std::size_t worker, Task task);
    bool yield_claim(std::size_t worker, Claim claim, WaitQueue queue);
    Queue& ready_queue(std::size_t worker, WaitQueue queue);
    std::optional<std::uint64_t> arm_wait_owned(std::size_t slot, WaitQueue queue);
    bool commit_park_owned(std::size_t worker, std::size_t slot, std::uint64_t operation);
    bool notify_owned(std::size_t slot, std::uint64_t operation);
    bool valid(ClaimWait wait) const;
    bool parked_wake_available(ClaimWait wait) const;
    bool park_pins(const Claim& claim) const noexcept;
    std::optional<ClaimWait> seal_reserved_park() noexcept;
    ParkPublication commit_reserved_park() noexcept;
    bool abort_reserved_park(bool explicit_before_suspend) noexcept;
    bool seal_reserved_wake() noexcept;
    WakePublication publish_reserved_wake() noexcept;
    bool abort_reserved_wake(bool explicit_before_effect) noexcept;
};

} // namespace neura::nvm
