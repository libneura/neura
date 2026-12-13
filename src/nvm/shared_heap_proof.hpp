#pragma once

#include "rendezvous_roots.hpp"

namespace neura::nvm {

// H1 proof for one non-moving heap, not NVM execution. This deliberately
// supports a validated subset of NVR schema tables: exact object layouts,
// homogeneous arrays/lists of scalar or exact reference type, signed/unsigned
// 64-bit word cells, and nil. Layout inheritance, interfaces, text/bytes,
// dynamic/mixed and aggregate cells, pointer/resource kernels, FFI, native
// frames and shared mutable objects are deliberately unsupported. Schema
// validation does not verify bytecode or authorize execution of an image.
// Mutators use serial access to the real Heap; no Heap::Ref escapes a
// mutex-protected scope. Drop removes a root, not a reachable object.
// A publication ticket holds a bounded global root; freezing valid graphs
// is irreversible, including through any previously rooted alias.
//
// Thread/worker affinity: each live Mutator stays on its entering thread.
// Join callers and release mutators before destruction. A parked continuation
// may outlive its old worker, but not this heap. Neither foreign callbacks
// nor rendezvous waits occur under the Heap lock. No scheduler/object lock is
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

    class Publication {
        friend class SharedHeapProof;
        Publication(std::uint64_t run, std::uint64_t sequence) : run_(run), sequence_(sequence) {}
        std::uint64_t run_;
        std::uint64_t sequence_;
    };

    class Mutator {
    public:
        Mutator(Mutator&& other) noexcept;
        Mutator(const Mutator&) = delete;
        Mutator& operator=(const Mutator&) = delete;
        ~Mutator();

        std::optional<Object> allocate(std::uint64_t scalar);
        std::optional<Object> object(std::uint32_t layout);
        std::optional<Object> collection(std::uint32_t type, std::size_t length);
        void put_scalar(Object object, std::size_t index, std::uint64_t scalar);
        void put_child(Object parent, std::size_t index, Object child);
        std::uint64_t get_scalar(Object object, std::size_t index);
        std::optional<Object> root_child(Object parent, std::size_t index);
        // Publication and revoke are linearized under the Heap mutex. A
        // successfully imported root remains valid after revocation. Roots
        // are unique per task/handle (copying a capability is not a new root);
        // explicitly dropping one invalidates that task's direct capability.
        std::optional<Publication> publish(Object object);
        std::optional<Object> import(Publication publication);
        bool revoke(Publication publication);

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
    SharedHeapProof(const nvr::Image& schema, std::size_t workers, std::size_t max_tasks,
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
    static constexpr std::size_t max_collection_length = 1024;
    struct NodeOwner { Key task{}; bool frozen = false; };
    struct Posted { std::uint64_t id = 0; ManagedRoot root{}; };
    const std::vector<nvr::Type> types_;
    const std::vector<nvr::Layout> layouts_;
    Heap heap_;
    RendezvousRoots roots_;
    std::mutex heap_mutex_;
    const std::size_t root_capacity_;
    std::vector<std::vector<ManagedRoot>> task_roots_;
    // Preallocated. No allocation, arbitrary callbacks, or blocking
    // rendezvous while tracing under the Heap mutex.
    std::vector<std::uint8_t> seen_;
    std::vector<std::uint64_t> work_;
    std::vector<NodeOwner> owners_;
    std::vector<Posted> publications_;
    std::vector<ManagedRoot> published_;
    std::uint64_t publication_id_ = 0;

    std::optional<Object> add_root(Key owner, std::uint64_t handle);
    std::uint32_t cell_type(Heap::Ref ref, std::size_t index) const;
    bool matches_type(std::uint64_t handle, std::uint32_t type) const;
    void check_write(Key owner, Object object);
    bool build_closure(std::span<const ManagedRoot> published, std::span<const ManagedRoot> global);
    std::optional<Publication> freeze(Key owner, Object object);
    Posted* posted(Key owner, Publication publication);
    std::vector<ManagedRoot>& roots_for(Key key);
    Heap::Ref resolve_locked(Key owner, Object object);
    void close(Mutator& mutator);
};

} // namespace neura::nvm
