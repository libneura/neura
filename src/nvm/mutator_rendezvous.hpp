#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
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
// Fixed worker indices; the caller joins/quiesces every user and releases any
// collector lease before destruction. This is not integrated into NVM.
class MutatorRendezvous {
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
        explicit Collection(MutatorRendezvous& owner, Epoch epoch) : owner_(&owner), epoch_(epoch) {}
        MutatorRendezvous* owner_;
        Epoch epoch_;
    };

    explicit MutatorRendezvous(std::size_t workers);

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

    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<Worker> workers_;
    std::size_t active_ = 0;
    Phase phase_ = Phase::Idle;
    Epoch epoch_ = 0;
    bool stopped_ = false;

    Worker& owned_active(std::size_t worker);
    void release(Epoch epoch);
};

} // namespace neura::nvm
