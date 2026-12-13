#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace neura::nvm {

// Stop-the-world handshake only. A worker must publish its roots and parked
// continuation before poll() or leave(), and must hold no scheduler/object
// lock needed by the collector. The mutex publishes preceding writes to the
// collector. Root storage, enumeration, task ownership, and liveness are
// separate concerns; reactors/providers may not retain or access managed
// references through this protocol.
//
// Fixed worker indices. Before destroying the wrapper, the caller must
// quiesce/join every entrant, mutator and collector API call. A previously
// acquired Collection may outlive the wrapper; the caller must still retain
// the heap and published roots until it is done. The VM uses this in
// opt-in rooted reference-authority diagnostics; this does not support
// general parallel managed mutation.
class MutatorRendezvous {
    struct SharedState;

public:
    using Epoch = std::uint64_t;

    class Collection {
    public:
        Collection(const Collection&) = delete;
        Collection& operator=(const Collection&) = delete;
        Collection(Collection&& other) noexcept;
        Collection& operator=(Collection&&) = delete;
        ~Collection();

    private:
        friend class MutatorRendezvous;
        explicit Collection(const std::shared_ptr<SharedState>& state, Epoch epoch)
            : state_(state), epoch_(epoch) {}
        std::shared_ptr<SharedState> state_;
        Epoch epoch_;
    };

    explicit MutatorRendezvous(std::size_t workers);
    MutatorRendezvous(const MutatorRendezvous&) = delete;
    MutatorRendezvous& operator=(const MutatorRendezvous&) = delete;
    ~MutatorRendezvous();

    // Admission waits through collection without counting the worker active.
    // False means shutdown; neither that caller nor a parked worker may mutate.
    // Misuse (wrong worker index, owner or state) is reported separately.
    bool enter(std::size_t worker);
    void leave(std::size_t worker);

    // The owning thread publishes roots before polling; true permits continued
    // managed access, false releases its registration on shutdown. It may wait
    // through multiple epochs if consecutive collections beat its resumption.
    bool poll(std::size_t worker);

    // Only one request can be outstanding. Epochs are nonzero and never reused,
    // including by a later rendezvous in the same process. acquire() cannot be
    // called from active mutator work. A live lease cannot be cancelled.
    std::optional<Epoch> request();
    std::optional<Collection> acquire(Epoch epoch);
    bool cancel(Epoch epoch);

    // Permanently close admission and cancel a pending request. Does not
    // interrupt mutators or break an already-acquired collector's exclusion.
    void stop();

private:
    enum class WorkerState { Idle, Entering, Active, AtSafepoint };
    struct Worker {
        WorkerState state = WorkerState::Idle;
        std::thread::id owner;
    };
    enum class Phase { Idle, Pending, Collecting };

    struct SharedState {
        explicit SharedState(std::size_t count) : workers(count) {}
        std::mutex mutex;
        std::condition_variable changed;
        std::vector<Worker> workers;
        std::size_t active = 0;
        Phase phase = Phase::Idle;
        Epoch epoch = 0;
        bool stopped = false;
    };

    const std::shared_ptr<SharedState> state_;

    static Worker& owned_active(SharedState& state, std::size_t worker);
    static void release(SharedState& state, Epoch epoch);
};

} // namespace neura::nvm
