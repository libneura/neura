#pragma once

#include "parallel_workers.hpp"
#include "rendezvous_roots.hpp"

#include <algorithm>
#include <array>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <utility>
#include <variant>

namespace neura::nvm {

// Isolated read-only boundary for a genuine Heap. The Tier-0 Execution
// diagnostic uses a synchronous single-operation handoff; the concurrent
// collection and migration APIs below are not used by that diagnostic.
// The heap and strict coordinator outlive joined callers. While workers are
// admitted, only this gate may access the Heap; the authority supplies the
// complete other-root snapshot and production tracer at world stop. The
// caller still proves typed frame coverage, exact ownership/no aliases, and
// no changes to managed slots or regions during these borrowed slices.
class PrivateHeapReadGate {
public:
    using Epoch = RendezvousRoots::Epoch;
    using Collect = RendezvousRoots::Collect;
    using Claim = ParallelWorkers::Claim;
    static constexpr std::size_t root_capacity = 128;
    enum class Status { Read, Bounds, Refused };
    enum class ReaderMode { Exclusive, Shared };
    enum class Store { Written, Bounds, Refused };

    // A single already charged store, authorized by the VM after proving
    // exact private-region ownership and rejecting aliases.
    struct WideStorePermit {
        ParallelWorkers::Task ticket;
        ManagedRoot receiver;
        std::uint64_t index;
        std::uint64_t bits;
    };

    struct Word {
        Status status = Status::Refused;
        std::uint64_t bits = 0;
    };

    class Parked {
        friend class PrivateHeapReadGate;
        Parked(Claim claim, RendezvousRoots::ContinuationKey key) : claim_(claim), key_(key) {}
        Claim claim_;
        RendezvousRoots::ContinuationKey key_;
    };

    // At most one bounded read or armed store. No view or Ref escapes. A Borrow is
    // thread-affine and must be destroyed before poll, park or finish.
    class Borrow {
    public:
        Borrow(const Borrow&) = delete;
        Borrow& operator=(const Borrow&) = delete;
        Borrow(Borrow&& other) noexcept
            : gate_(std::exchange(other.gate_, nullptr)), worker_(other.worker_),
              lock_(std::move(other.lock_)), attempted_(other.attempted_) {}
        Borrow& operator=(Borrow&&) = delete;
        ~Borrow() {
            if (!gate_) return;
            if (gate_->workers_[worker_].thread != std::this_thread::get_id()) std::terminate();
            std::visit([](auto& lock) { lock.unlock(); }, lock_);
            gate_->workers_[worker_].borrowed = false;
        }

        Word load(std::uint64_t handle, std::uint32_t type, std::uint64_t index) {
            if (!gate_ || gate_->workers_[worker_].thread != std::this_thread::get_id() ||
                std::exchange(attempted_, true)) return {};
            return gate_->load(gate_->workers_[worker_], handle, type, index);
        }

        Store store_wide(std::uint64_t handle, std::uint32_t type,
                         std::uint64_t index, std::uint64_t bits) {
            if (!gate_ || gate_->workers_[worker_].thread != std::this_thread::get_id() ||
                !std::holds_alternative<Exclusive>(lock_) || std::exchange(attempted_, true))
                return Store::Refused;
            return gate_->store_wide(gate_->workers_[worker_], handle, type, index, bits);
        }

    private:
        friend class PrivateHeapReadGate;
        using Exclusive = std::unique_lock<std::shared_mutex>;
        using Shared = std::shared_lock<std::shared_mutex>;
        using Lease = std::variant<Exclusive, Shared>;

        static Lease acquire(PrivateHeapReadGate& gate) {
            if (gate.mode_ == ReaderMode::Shared) return Lease(std::in_place_type<Shared>, gate.heap_mutex_);
            return Lease(std::in_place_type<Exclusive>, gate.heap_mutex_);
        }

        Borrow(PrivateHeapReadGate& gate, std::size_t worker)
            : gate_(&gate), worker_(worker), lock_(acquire(gate)) {}
        PrivateHeapReadGate* gate_;
        std::size_t worker_;
        Lease lock_;
        bool attempted_ = false;
    };

    PrivateHeapReadGate(Heap& heap, ParallelWorkers& scheduler, const nvr::Image& verified,
                        std::size_t workers, std::size_t tasks, ReaderMode mode = ReaderMode::Exclusive,
                        std::optional<WideStorePermit> write = {})
        : heap_(heap), scheduler_(scheduler), types_(verified.types), workers_(workers),
          roots_(workers, root_capacity, tasks), mode_(mode), write_(write) {
        if (write_ && (mode_ != ReaderMode::Exclusive || workers != 1 || tasks != 1))
            throw std::invalid_argument("a native wide store requires one exclusive owner and no collector");
    }

    // The publisher retains all original roots until begin has succeeded.
    // Packet correctness is the caller's responsibility; insufficient or
    // physically invalid views must not permit collection.
    bool begin(std::size_t worker, const Claim& claim, std::span<const ManagedRoot> complete) {
        if (complete.size() > root_capacity || !current(worker, claim) ||
            (write_ && (claim.task() != write_->ticket || !claim.initial_tenure()))) return false;
        if (!roots_.enter(worker)) return false;
        const auto task = roots_.bind_task(worker);
        if (!task) {
            roots_.finish(worker);
            return false;
        }
        std::lock_guard lock(phase_mutex_);
        auto& view = workers_[worker];
        view.claim = claim;
        view.task = *task;
        view.thread = std::this_thread::get_id();
        view.count = complete.size();
        std::ranges::copy(complete, view.packet.begin());
        return true;
    }

    std::optional<Borrow> borrow(std::size_t worker, const Claim& claim) {
        auto* view = owner(worker, claim);
        if (!view) return std::nullopt;
        {
            std::lock_guard lock(phase_mutex_);
            if (stopped_ || pending_) return std::nullopt;
        }
        // Admission was consumed before any subsequent request. A request
        // may wait for this bounded observation, but not admit a later one.
        Borrow borrow(*this, worker);
        view->borrowed = true;
        return borrow;
    }

    // On false, no further managed access is permitted. A false result
    // while holding a Borrow is misuse; the owner must first drop it.
    bool poll(std::size_t worker, const Claim& claim) {
        auto* view = owner(worker, claim);
        if (!view) return false;
        const auto status = roots_.poll(worker, packet(*view));
        if (status == RendezvousRoots::Poll::Stopped) {
            std::lock_guard lock(phase_mutex_);
            *view = {};
            return false;
        }
        return status == RendezvousRoots::Poll::Continue;
    }

    std::optional<Parked> park(std::size_t worker, const Claim& claim) {
        if (write_) return std::nullopt;
        auto* view = owner(worker, claim);
        if (!view) return std::nullopt;
        const auto key = roots_.park_task(worker, view->task, packet(*view));
        if (!key) return std::nullopt;
        std::lock_guard lock(phase_mutex_);
        *view = {};
        return Parked(claim, *key);
    }

    // Enrolls the new owner, restores its typed packet under its exact
    // scheduler tenure, and only then retires the old parked publication.
    // The caller guarantees its parked frame mirrors this immutable view
    // before using that frame. This API does not restore VM frames.
    bool resume(std::size_t worker, const Claim& claim, const Parked& parked) {
        if (!claim.immediately_after(parked.claim_) || !current(worker, claim) ||
            !roots_.claim_task(worker, parked.key_)) return false;
        auto& view = workers_[worker];
        const auto count = roots_.snapshot_claim(worker, parked.key_, view.packet);
        if (!count) {
            roots_.abort_claim(worker, parked.key_);
            return false;
        }
        {
            std::lock_guard lock(phase_mutex_);
            view.claim = claim;
            view.task = parked.key_.task;
            view.thread = std::this_thread::get_id();
            view.count = *count;
        }
        roots_.confirm_claim(worker, parked.key_);
        return true;
    }

    // Transfer any surviving managed results to another registered root
    // before finish. This profile can produce only scalar receipts.
    bool finish(std::size_t worker, const Claim& claim) {
        auto* view = owner(worker, claim);
        if (!view) return false;
        roots_.finish(worker);
        std::lock_guard lock(phase_mutex_);
        *view = {};
        return true;
    }

    std::optional<Epoch> request() {
        std::lock_guard lock(phase_mutex_);
        if (stopped_ || pending_ || write_) return std::nullopt;
        pending_ = roots_.request();
        return pending_;
    }

    bool cancel(Epoch epoch) {
        std::lock_guard lock(phase_mutex_);
        if (pending_ != epoch || collecting_ || !roots_.cancel(epoch)) return false;
        pending_.reset();
        return true;
    }

    // Neither supplier may re-enter this gate. The first supplies all
    // independent roots at world stop; the second must trace and sweep.
    template<class OtherRoots, class Trace>
    Collect collect(Epoch epoch, OtherRoots&& other, Trace&& trace) {
        {
            std::lock_guard lock(phase_mutex_);
            if (pending_ != epoch || collecting_) return Collect::NoLease;
            const auto here = std::this_thread::get_id();
            if (std::ranges::any_of(workers_, [&](const Worker& worker) { return worker.thread == here; }))
                return Collect::NoLease;
            collecting_ = true;
        }
        const auto release = [&] {
            std::lock_guard lock(phase_mutex_);
            collecting_ = false;
            pending_.reset();
        };
        try {
            const auto result = roots_.collect(epoch, heap_, std::forward<OtherRoots>(other),
                [&](Heap& heap, std::span<const ManagedRoot> active, std::span<const ManagedRoot> separate) {
                    std::lock_guard lock(heap_mutex_);
                    std::forward<Trace>(trace)(heap, active, separate);
                });
            release();
            return result;
        } catch (...) {
            // An exception before acquisition must not strand the registry
            // epoch. A fault after the lease was acquired already released
            // it during unwinding and cancel is then a harmless refusal.
            roots_.cancel(epoch);
            release();
            throw;
        }
    }

    // Cancels future access; does not revoke an acquired collector or
    // destruct a packet behind a live owner. Destroy only after all workers
    // and collectors return. Abandoned parked packets are held until stop.
    void stop() {
        std::lock_guard lock(phase_mutex_);
        stopped_ = true;
        roots_.stop();
        if (!collecting_) pending_.reset();
    }

private:
    struct Worker {
        std::thread::id thread;
        std::optional<Claim> claim;
        RendezvousRoots::TaskKey task{};
        std::array<ManagedRoot, root_capacity> packet{};
        std::size_t count = 0;
        bool borrowed = false;
    };

    bool current(std::size_t worker, const Claim& claim) {
        return worker < workers_.size() && scheduler_.owns_claim(worker, claim);
    }

    // One caller/thread per coordinator worker index. The strict
    // coordinator prevents simultaneous native tenure on one index.
    Worker* owner(std::size_t worker, const Claim& claim) {
        if (worker >= workers_.size()) return nullptr;
        auto& view = workers_[worker];
        {
            std::lock_guard lock(phase_mutex_);
            if (view.thread != std::this_thread::get_id() || view.claim != claim || view.borrowed)
                return nullptr;
        }
        // Never touch the coordinator while a raw heap borrow is held.
        return current(worker, claim) ? &view : nullptr;
    }

    static std::span<const ManagedRoot> packet(const Worker& worker) {
        return std::span(worker.packet).first(worker.count);
    }

    bool scalar_wide_array(std::uint32_t type) const {
        if (type >= types_.size()) return false;
        const auto& array = types_[type];
        if (array.kind != nvr::TypeKind::Array || array.reference >= types_.size()) return false;
        const auto& element = types_[array.reference];
        return element.width == 64 &&
               (element.kind == nvr::TypeKind::Signed || element.kind == nvr::TypeKind::Unsigned);
    }

    Word load(const Worker& worker, std::uint64_t handle, std::uint32_t type, std::uint64_t index) const {
        // Shared mode admits only these const reads. Heap::find reads the
        // handle table; shape/length/width read the fixed entry header; the
        // scalar load memcpy reads initialized backing bytes. None update
        // stats, allocator/trace metadata, inline caches or slot bits.
        const Heap& heap = heap_;
        if (write_ || !scalar_wide_array(type)) return {};
        const auto root = std::ranges::find_if(packet(worker), [&](const ManagedRoot& root) {
            return root.handle == handle && root.heap_type == type && root.kind == EntryKind::Array;
        });
        if (root == packet(worker).end() || !root->matches_live(heap)) return {};
        const auto entry = heap.find(handle);
        if (heap.declared_width(entry) != ElementWidth::W8) return {};
        if (index >= heap.length(entry)) return {Status::Bounds, 0};
        return {Status::Read, heap.element(entry, static_cast<std::size_t>(index))};
    }

    Store store_wide(const Worker& worker, std::uint64_t handle, std::uint32_t type,
                     std::uint64_t index, std::uint64_t bits) {
        // Only reached under the unique Heap lock, by the initial exact
        // native tenure. The one-shot outlives any Borrow or root re-entry.
        if (!write_ || !worker.claim || worker.claim->task() != write_->ticket ||
            !worker.claim->initial_tenure() || std::exchange(write_spent_, true)) return Store::Refused;
        const auto& expected = write_->receiver;
        if (handle != expected.handle || type != expected.heap_type || expected.kind != EntryKind::Array ||
            index != write_->index || bits != write_->bits || !scalar_wide_array(type) ||
            heap_.has_storage_aliases()) return Store::Refused;
        if (!std::ranges::any_of(packet(worker), [&](const auto& root) {
                return root.handle == handle && root.heap_type == type && root.kind == expected.kind;
            }) || !expected.matches_live(heap_)) return Store::Refused;
        const auto entry = heap_.find(handle);
        if (!heap_.in_region(entry) || heap_.declared_width(entry) != ElementWidth::W8 ||
            heap_.elements(entry).width != ElementWidth::W8) return Store::Refused;
        if (index >= heap_.length(entry)) return Store::Bounds;
        // Physically W8 storage cannot widen, allocate, publish a
        // managed edge, change shape or retain a raw address.
        heap_.set_element(entry, static_cast<std::size_t>(index), bits);
        return Store::Written;
    }

    Heap& heap_;
    ParallelWorkers& scheduler_;
    const std::vector<nvr::Type> types_;
    std::vector<Worker> workers_;
    RendezvousRoots roots_;
    std::mutex phase_mutex_;
    // The collector always takes exclusive ownership after root rendezvous.
    std::shared_mutex heap_mutex_;
    const ReaderMode mode_;
    const std::optional<WideStorePermit> write_;
    bool write_spent_ = false;
    std::optional<Epoch> pending_;
    bool collecting_ = false;
    bool stopped_ = false;
};

} // namespace neura::nvm
