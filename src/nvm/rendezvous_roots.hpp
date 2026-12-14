#pragma once

#include "heap_roots.hpp"
#include "mutator_rendezvous.hpp"

namespace neura::nvm {

// Experimental H1 composition seam. Legacy fixed-worker snapshots may
// be parked and re-entered on the same registration. For migration, use
// bounded task snapshots keyed independently of worker indices.
// Before integration, interpreted frame scans must enumerate initialized,
// strongly rooted reference slots and temporary roots; generated tiers must
// publish equivalent stack/register roots, including live inlined values,
// return/exception state, and all scratch or host-call arguments at every
// legal safepoint. The collector also needs the scheduler/provider/heap-builder
// root sources and the full existing tracer, not the test's fixture tracer.
// Registry validation checks existence and exact physical type/kind, not
// whether the frame producer omitted a logically required root (or supplied
// an uninitialized word that happens to name a valid object).
//
// Quiesce all wrapper methods before destroying this registry. A worker must
// hold no queue/object lock needed for root enumeration or tracing when it
// acknowledges a safepoint. Reactors/providers cannot retain raw managed refs.
class RendezvousRoots {
public:
    using Root = ManagedRoot;
    struct TaskKey {
        std::uint64_t run;
        std::uint64_t task;
        std::size_t slot;
        bool operator==(const TaskKey&) const = default;
    };
    struct ContinuationKey {
        TaskKey task;
        std::uint64_t version;
        bool operator==(const ContinuationKey&) const = default;
    };
    using Epoch = MutatorRendezvous::Epoch;
    enum class Poll { Continue, RootsTooLarge, Stopped };
    enum class Collect { Completed, NoLease, IncompleteViews, InvalidRoot, WrongParkedInventory };

    RendezvousRoots(std::size_t workers, std::size_t capacity_per_view,
                    std::size_t max_tasks = 0);

    // enter makes the prior parked snapshot stale by returning ownership to
    // the mutator. park transfers ownership into the registry; finish drops
    // only roots provably no longer needed by this registration.
    bool enter(std::size_t worker);
    bool park(std::size_t worker, std::span<const Root> complete);

    // Task-backed publication. Allocate while already admitted; no task is
    // added if capacity is unavailable. After parking, the task record owns
    // the roots and the publishing worker has relinquished managed access.
    // On a failed park the worker still owns its task and refs; do not enqueue
    // or suspend it. Scope/wait/result/provider roots belong to their own
    // sources unless included in this immutable continuation packet.
    std::optional<TaskKey> bind_task(std::size_t worker);
    std::optional<ContinuationKey> park_task(std::size_t worker, TaskKey task,
                                             std::span<const Root> complete);

    // Enroll the claimant as a mutator first. A successful claim retains the
    // parked packet until confirm_claim follows successful restoration of the
    // task-owned continuation. Finish/poll/park are illegal while claiming.
    // Abort only before restoration commits, leaving the packet and ticket
    // parked. Scheduler dispatch must not publish a runnable ticket before
    // park_task returns or hold scheduling locks across these APIs.
    bool claim_task(std::size_t worker, ContinuationKey key);
    // Copy the pinned immutable root IDs without borrowing Heap entries or
    // task storage. Only a valid claimant can read; a too-small destination
    // is untouched. Returning the claim with abort_claim retains ownership.
    std::optional<std::size_t> snapshot_claim(std::size_t worker, ContinuationKey key,
                                               std::span<Root> destination);
    void confirm_claim(std::size_t worker, ContinuationKey key);
    void abort_claim(std::size_t worker, ContinuationKey key);

    // Call only after moving surviving results/outbound refs to their owning
    // registered source. No queue/result-in-flight ownership is inferred here.
    void finish(std::size_t worker);
    Poll poll(std::size_t worker, std::span<const Root> complete);
    std::optional<Epoch> request();
    bool cancel(Epoch epoch);
    void stop();

    // The caller supplies every other strong root at the moment the lease is
    // held (globals, channel buffers, pending transfers, provider-owned values,
    // etc.). The supplier returns a view into stable storage, not a temporary
    // container. Both callbacks execute with no registry mutex held, only with
    // mutators stopped. It must use the existing heap graph traversal (including
    // special language-managed references), and preserve its failure semantics.
    // No callback runs if any publication is incomplete, stale or invalid.
    template<class OtherRoots, class TraceAndSweep>
    Collect collect(Epoch epoch, Heap& heap, OtherRoots&& other_roots,
                    TraceAndSweep&& trace_and_sweep) {
        return collect_impl(epoch, heap, std::nullopt,
                            std::forward<OtherRoots>(other_roots), std::forward<TraceAndSweep>(trace_and_sweep));
    }

    // The scheduler supplies a closed inventory of detached continuations
    // (not just a count). Check each run, task incarnation, physical slot
    // and park version against the registry while the stop lease is live.
    // Keys must be in ascending physical-slot order (no copies or allocation).
    // Active worker views still require a current-epoch acknowledgement;
    // the legacy anonymous worker-park view is not a listed continuation.
    // The borrowed inventory must remain stable until this call returns.
    template<class OtherRoots, class TraceAndSweep>
    Collect collect_exact(Epoch epoch, Heap& heap, std::span<const ContinuationKey> parked,
                          OtherRoots&& other_roots, TraceAndSweep&& trace_and_sweep) {
        return collect_impl(epoch, heap, parked,
                            std::forward<OtherRoots>(other_roots), std::forward<TraceAndSweep>(trace_and_sweep));
    }

private:
    template<class OtherRoots, class TraceAndSweep>
    Collect collect_impl(Epoch epoch, Heap& heap, std::optional<std::span<const ContinuationKey>> parked,
                         OtherRoots&& other_roots, TraceAndSweep&& trace_and_sweep) {
        auto lease = rendezvous_.acquire(epoch);
        if (!lease) return Collect::NoLease;
        std::size_t count = 0;
        {
            std::lock_guard lock(mutex_);
            // Clear the wrapper's advisory pending epoch. The live lease
            // still excludes entry, resumption, and another request.
            if (pending_ == epoch) pending_ = 0;
            if (parked && !matches_parked_inventory(*parked)) return Collect::WrongParkedInventory;
            for (const auto& view : views_) {
                if (view.state == State::Idle) continue;
                if (parked && view.state == State::Parked) return Collect::WrongParkedInventory;
                if (!view.complete || (view.state == State::Active && view.epoch != epoch))
                    return Collect::IncompleteViews;
                std::copy_n(view.roots.begin(), view.count, scratch_.begin() + count);
                count += view.count;
            }
            for (const auto& task : tasks_) {
                if (task.state == TaskState::Claiming) return Collect::IncompleteViews;
                if (task.state != TaskState::Parked) continue;
                std::copy_n(task.roots.begin(), task.count, scratch_.begin() + count);
                count += task.count;
            }
        }
        const std::span<const Root> published(scratch_.data(), count);
        auto valid = [&heap](const Root& root) { return root.matches_live(heap); };
        const std::span<const Root> other = std::forward<OtherRoots>(other_roots)();
        if (!std::ranges::all_of(other, valid) || !std::ranges::all_of(published, valid))
            return Collect::InvalidRoot;
        std::forward<TraceAndSweep>(trace_and_sweep)(heap, published, other);
        return Collect::Completed;
    }

    static constexpr auto no_task = std::numeric_limits<std::size_t>::max();
    enum class State { Idle, Active, Parked, Claiming };
    enum class TaskState { Free, Active, Parked, Claiming };
    struct TaskView {
        TaskState state = TaskState::Free;
        std::uint64_t id = 0;
        std::uint64_t continuation = 0;
        std::size_t count = 0;
        std::vector<Root> roots;
    };
    struct View {
        State state = State::Idle;
        std::thread::id owner;
        Epoch epoch = 0;
        bool complete = false;
        std::size_t count = 0;
        std::vector<Root> roots;
        std::size_t task = no_task;
    };
    MutatorRendezvous rendezvous_;
    std::mutex mutex_;
    std::vector<View> views_;
    const std::uint64_t run_;
    std::uint64_t task_sequence_ = 0;
    std::vector<TaskView> tasks_;
    std::vector<std::size_t> free_tasks_;
    std::vector<Root> scratch_;
    bool matches_parked_inventory(std::span<const ContinuationKey> expected) const noexcept;
    Epoch pending_ = 0;
    bool stopped_ = false;

    View& owned(std::size_t worker, State state = State::Active);
    TaskView* lookup(TaskKey key);
    TaskView& owned_claim(std::size_t worker, ContinuationKey key);
    void release_task(View& view);
    static void abandon(View& view);
    static bool publish(View& view, std::span<const Root> roots, Epoch epoch);
    bool cancel_locked(Epoch epoch);
};

} // namespace neura::nvm
