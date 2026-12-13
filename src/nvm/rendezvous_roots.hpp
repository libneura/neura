#pragma once

#include "heap.hpp"
#include "mutator_rendezvous.hpp"

namespace neura::nvm {

// Experimental H1 composition seam. Each fixed registration may hold one
// parked continuation. A parked registration and its roots belong to that
// continuation until it re-enters or is explicitly retired under exclusion.
// Retire occupied registrations only via enter() + finish() after transferring
// or dropping their references. Do not assign parked registrations to unrelated
// tasks. Worker multiplexing/migration needs an additional rooted handoff layer.
//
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
    struct Root {
        std::uint64_t handle;  // nonzero initialized strong root, never a Heap::Ref
        std::uint32_t heap_type;
        EntryKind kind;
    };
    using Epoch = MutatorRendezvous::Epoch;
    enum class Poll { Continue, RootsTooLarge, Stopped };
    enum class Collect { Completed, NoLease, IncompleteViews, InvalidRoot };

    RendezvousRoots(std::size_t workers, std::size_t capacity_per_worker);

    // enter makes the prior parked snapshot stale by returning ownership to
    // the mutator. park transfers ownership into the registry; finish drops
    // only roots provably no longer needed by this registration.
    bool enter(std::size_t worker);
    bool park(std::size_t worker, std::span<const Root> complete);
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
        auto lease = rendezvous_.acquire(epoch);
        if (!lease) return Collect::NoLease;
        std::size_t count = 0;
        {
            std::lock_guard lock(mutex_);
            // Clear the wrapper's advisory pending epoch. The live lease
            // still excludes entry, resumption, and another request.
            if (pending_ == epoch) pending_ = 0;
            for (const auto& view : views_) {
                if (view.state == State::Idle) continue;
                if (!view.complete || (view.state == State::Active && view.epoch != epoch))
                    return Collect::IncompleteViews;
                std::copy_n(view.roots.begin(), view.count, scratch_.begin() + count);
                count += view.count;
            }
        }
        const std::span<const Root> published(scratch_.data(), count);
        auto valid = [&heap](const Root& root) {
            const auto ref = heap.find(root.handle);
            return ref && heap.type(ref) == root.heap_type && heap.kind(ref) == root.kind;
        };
        const std::span<const Root> other = std::forward<OtherRoots>(other_roots)();
        if (!std::ranges::all_of(other, valid) || !std::ranges::all_of(published, valid))
            return Collect::InvalidRoot;
        std::forward<TraceAndSweep>(trace_and_sweep)(heap, published, other);
        return Collect::Completed;
    }

private:
    enum class State { Idle, Active, Parked };
    struct View {
        State state = State::Idle;
        std::thread::id owner;
        Epoch epoch = 0;
        bool complete = false;
        std::size_t count = 0;
        std::vector<Root> roots;
    };
    MutatorRendezvous rendezvous_;
    std::mutex mutex_;
    std::vector<View> views_;
    std::vector<Root> scratch_;
    Epoch pending_ = 0;
    bool stopped_ = false;

    View& owned(std::size_t worker);
    static void abandon(View& view);
    static bool publish(View& view, std::span<const Root> roots, Epoch epoch);
    bool cancel_locked(Epoch epoch);
};

} // namespace neura::nvm
