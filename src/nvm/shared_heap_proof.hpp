#pragma once

#include "rendezvous_roots.hpp"

namespace neura::nvm {

// H1 proof for one non-moving heap, not NVM execution. This deliberately
// supports exactly one fixed typed object layout (scalar field and optional
// strong same-task child), no FFI, shared mutable objects, scheduler refs,
// weak roots, storage aliases, or foreign/provider participants. mutators use
// serial access to the real Heap; no Heap::Ref escapes a mutex-protected scope.
// Drop removes an application root, not an object; a rooted parent may still
// keep the child alive. Every retained application handle names a rooted
// object in the current task, or is rejected before reaching Heap.
//
// Thread/worker affinity: each live Mutator stays on its entering thread.
// Join callers and release mutators before destruction. A parked continuation
// may outlive its old worker, but not this heap. Neither callbacks nor waits
// in rendezvous are made under the Heap lock. No scheduler/object lock is
// acquired here or permitted at a safepoint. Trace/mark/sweep happens only on
// the collector obtaining the world lease; no background freeing or I/O.
//
// Integration still requires the actual task continuation/queue transition,
// full interpreter and generated-tier root enumerators, strong/weak/alias
// semantics, the production graph tracer and scheduler-owned roots, and
// audited provider handoff. This object graph must not replace those rules.
class SharedHeapProof {
    using Key = RendezvousRoots::TaskKey;

public:
    using Epoch = RendezvousRoots::Epoch;
    using Continuation = RendezvousRoots::ContinuationKey;

    class Object {
        friend class SharedHeapProof;
        Object(Key key, std::uint64_t id) : key_(key), id_(id) {}
        Key key_;
        std::uint64_t id_;
    };

    class Mutator {
    public:
        Mutator(Mutator&& other) noexcept;
        Mutator(const Mutator&) = delete;
        Mutator& operator=(const Mutator&) = delete;
        ~Mutator();

        std::optional<Object> allocate(std::uint64_t scalar);
        void set_scalar(Object object, std::uint64_t scalar);
        void set_child(Object parent, Object child);
        std::uint64_t scalar(Object object);
        std::optional<std::uint64_t> child_scalar(Object parent);
        void drop(Object object);
        bool poll();
        std::optional<Continuation> park();

    private:
        friend class SharedHeapProof;
        Mutator(SharedHeapProof& owner, std::size_t worker, Key key);
        SharedHeapProof& live() const;

        SharedHeapProof* owner_;
        std::size_t worker_;
        Key key_;
        std::thread::id thread_;
    };

    struct Collection {
        RendezvousRoots::Collect status;
        std::size_t reclaimed;
    };

    // max_handles bounds lifetime allocations and collector scratch in this
    // experiment, not an NVM live-cell budget. Failure leaves root ownership
    // unchanged. root_capacity constrains roots per task.
    SharedHeapProof(std::size_t workers, std::size_t max_tasks,
                    std::size_t root_capacity, std::size_t max_handles);
    std::optional<Mutator> start(std::size_t worker);
    std::optional<Mutator> resume(std::size_t worker, Continuation key);
    std::optional<Epoch> request() { return roots_.request(); }
    bool cancel(Epoch epoch) { return roots_.cancel(epoch); }
    Collection collect(Epoch epoch);
    void stop() { roots_.stop(); }

private:
    static constexpr std::uint32_t layout = 0;
    static constexpr std::uint32_t scalar_field = 0;
    static constexpr std::uint32_t child_field = 1;
    Heap heap_;
    RendezvousRoots roots_;
    std::mutex heap_mutex_;
    const std::size_t root_capacity_;
    std::vector<std::vector<ManagedRoot>> task_roots_;
    // Preallocated. No allocation, arbitrary callbacks, or blocking
    // rendezvous while tracing under the Heap mutex.
    std::vector<std::uint8_t> seen_;
    std::vector<std::uint64_t> work_;

    std::vector<ManagedRoot>& roots_for(Key key);
    Heap::Ref resolve_locked(Key owner, Object object);
    void close(Mutator& mutator);
};

} // namespace neura::nvm
