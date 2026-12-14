#pragma once

#include "parallel_workers.hpp"
#include "rendezvous_roots.hpp"

#include <algorithm>
#include <atomic>
#include <array>
#include <functional>
#include <type_traits>
#include <mutex>
#include <limits>
#include <shared_mutex>
#include <stdexcept>
#include <utility>
#include <variant>

namespace neura::nvm {

// Isolated, bounded accesses to a real Heap. Tier-0 diagnostics can use
// an exclusive read/store, or shared reads with a stopped-world collection.
// The disjoint stores are a standalone ownership proof, not a VM mode.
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
    enum class Store { Prepared, Written, Bounds, Refused };

    // An authority-created gate may bind exactly one fresh peer tenure.
    // Construct it only after transfer, before any lender can arm.
    struct PreArmHandoff {
        Claim retired;
        Claim selected;
        std::size_t from;
        std::size_t to;
    };

    struct FieldWord {
        std::uint32_t index;
        std::uint64_t bits;
        bool operator==(const FieldWord&) const = default;
    };

    // One ordered pre-authorized write set. Array stores permit one word.
    // Object stores permit a second word on the same or another private
    // backing; both words and their init bitmaps belong to one exact worker.
    struct WideStorePermit {
        ParallelWorkers::Task ticket;
        ManagedRoot receiver;
        std::uint64_t index;
        std::uint64_t bits;
        std::optional<PreArmHandoff> handoff{};
        std::optional<FieldWord> second_field{};
        std::optional<ManagedRoot> second_receiver{}; // Omitted when both fields use receiver.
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

private:
    struct ArmedStore {
        Heap::Ref ref;
        std::uint64_t index;
        std::uint64_t bits;
        EntryKind kind = EntryKind::Array;
        struct Field { Heap::Ref ref; FieldWord word; };
        std::optional<Field> second_field{};
    };
    enum class PairDecision { Open, Sealed, Committed, Aborted };

public:
    // At most one bounded read or armed backing write. No view or Ref escapes. A Borrow is
    // thread-affine and must be destroyed before poll, park or finish.
    class Borrow {
    public:
        Borrow(const Borrow&) = delete;
        Borrow& operator=(const Borrow&) = delete;
        Borrow(Borrow&& other) noexcept
            : gate_(std::exchange(other.gate_, nullptr)), worker_(other.worker_),
              lock_(std::move(other.lock_)), armed_(std::exchange(other.armed_, std::nullopt)),
              attempted_(other.attempted_) {}
        Borrow& operator=(Borrow&&) = delete;
        ~Borrow() {
            if (!gate_) return;
            if (gate_->workers_[worker_].thread != std::this_thread::get_id()) std::terminate();
            if (armed_ && gate_->disjoint_) gate_->abandon_armed_store();
            armed_.reset();
            std::visit([](auto& lock) { lock.unlock(); }, lock_);
            gate_->workers_[worker_].borrowed = false;
        }

        Word load(std::uint64_t handle, std::uint32_t type, std::uint64_t index) {
            if (!gate_ || gate_->workers_[worker_].thread != std::this_thread::get_id() ||
                std::exchange(attempted_, true)) return {};
            return gate_->load(gate_->workers_[worker_], handle, type, index);
        }

        Store prepare_wide_store(std::uint64_t handle, std::uint32_t type,
                                 std::uint64_t index, std::uint64_t bits) {
            if (!owned_here() || (!std::holds_alternative<Exclusive>(lock_) && !gate_->disjoint_) ||
                std::exchange(attempted_, true)) return Store::Refused;
            return gate_->prepare_wide_store(gate_->workers_[worker_], handle, type, index, bits, armed_);
        }

        Store prepare_scalar_field_store(std::uint64_t handle, std::uint32_t layout,
                                         std::uint32_t field, std::uint64_t bits) {
            return prepare_scalar_fields(handle, layout, {field, bits});
        }

        Store prepare_scalar_fields(std::uint64_t handle, std::uint32_t layout, FieldWord first,
                                    std::optional<FieldWord> second = {},
                                    std::optional<ManagedRoot> second_receiver = {}) {
            if (!owned_here() || !gate_->disjoint_ || std::exchange(attempted_, true)) return Store::Refused;
            return gate_->prepare_field_store(gate_->workers_[worker_], handle, layout, first, second,
                                              second_receiver, armed_);
        }

        // Cooperative relinquishment only. An already sealed decision owns
        // this exact arm until it publishes or aborts; the worker must keep
        // its rooted borrow instead of tearing it down behind that decision.
        bool withdraw_prepared_store() noexcept {
            if (!owned_here() || !armed_ || !gate_->disjoint_) return false;
            auto expected = PairDecision::Open;
            if (!gate_->pair_decision_.compare_exchange_strong(expected, PairDecision::Aborted,
                    std::memory_order_acq_rel) && expected != PairDecision::Aborted) return false;
            armed_.reset();
            return true;
        }

        Store commit_wide_store() noexcept {
            if (!owned_here() || !armed_ || (gate_->disjoint_ &&
                gate_->pair_decision_.load(std::memory_order_acquire) != PairDecision::Committed))
                return Store::Refused;
            // The armed Ref and its exact storage are still covered by this
            // loan. All fallible admission checks already ran. A violation
            // now is an invariant failure, not a retry/partial success.
            const auto store = *std::exchange(armed_, std::nullopt);
            if (store.kind == EntryKind::Object) {
                gate_->heap_.set_field(store.ref, static_cast<std::uint32_t>(store.index), store.bits);
                if (const auto second = store.second_field)
                    gate_->heap_.set_field(second->ref, second->word.index, second->word.bits);
            } else if (!gate_->heap_.store_existing_wide_region_word(store.ref, store.index, store.bits))
                std::terminate();
            return Store::Written;
        }

        // The live single-writer VM already committed its own opcode.
        // Concurrent pairs must go through a separate authority decision.
        Store store_wide(std::uint64_t handle, std::uint32_t type,
                         std::uint64_t index, std::uint64_t bits) {
            if (!gate_ || gate_->disjoint_) return Store::Refused;
            const auto result = prepare_wide_store(handle, type, index, bits);
            return result == Store::Prepared ? commit_wide_store() : result;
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
        bool owned_here() const {
            return gate_ && gate_->workers_[worker_].thread == std::this_thread::get_id();
        }

        PrivateHeapReadGate* gate_;
        std::size_t worker_;
        Lease lock_;
        std::optional<ArmedStore> armed_;
        bool attempted_ = false;
    };

    PrivateHeapReadGate(Heap& heap, ParallelWorkers& scheduler, const nvr::Image& verified,
                        std::size_t workers, std::size_t tasks, ReaderMode mode = ReaderMode::Exclusive,
                        std::optional<WideStorePermit> write = {})
        : heap_(heap), scheduler_(scheduler), types_(verified.types), layouts_(verified.layouts), workers_(workers),
          roots_(workers, root_capacity, tasks), mode_(mode), write_(write) {
        if (write_ && (write_->handoff || mode_ != ReaderMode::Exclusive || workers != 1 || tasks != 1))
            throw std::invalid_argument("a native wide store requires one exclusive owner and no collector");
    }

    static constexpr unsigned maximum_store_width = 4;

    // Legacy array permits remain exactly a pair. Ordinary disjoint scalar
    // object permits can select a bounded FIFO prefix; every mutable loan
    // still belongs to one immutable strict claim in a single heap domain.
    PrivateHeapReadGate(Heap& heap, ParallelWorkers& scheduler, const nvr::Image& verified,
                        std::array<WideStorePermit, 2> disjoint)
        : PrivateHeapReadGate(heap, scheduler, verified, std::span<const WideStorePermit>(disjoint)) {}

    PrivateHeapReadGate(Heap& heap, ParallelWorkers& scheduler, const nvr::Image& verified,
                        std::span<const WideStorePermit> disjoint)
        : heap_(heap), scheduler_(scheduler), types_(verified.types), layouts_(verified.layouts),
          workers_(checked_store_width(disjoint)), roots_(workers_.size(), root_capacity, workers_.size()),
          mode_(ReaderMode::Shared), write_(), disjoint_(std::in_place, disjoint.begin(), disjoint.end()) {
        if (!validate_disjoint() || !validate_prearm_handoffs())
            throw std::invalid_argument("store cohort requires distinct exact backing and live sealed claims");
    }

    ~PrivateHeapReadGate() {
        if (pair_decision_.load(std::memory_order_acquire) == PairDecision::Sealed) std::terminate();
    }

    // One lexical authority, one lifetime, no external callbacks under a
    // gate/heap lock. The workers must hold their exact already-armed loans
    // until the owner settles this decision. No new owner admission, park or
    // collect can substitute them. A stop/withdrawal that already won Open
    // prevents sealing. One arriving after Sealed cannot drop these live
    // loans behind the publication; it may stop future admissions.
    class SealedStoreGrant {
    public:
        SealedStoreGrant(const SealedStoreGrant&) = delete;
        SealedStoreGrant& operator=(const SealedStoreGrant&) = delete;
        SealedStoreGrant(SealedStoreGrant&& other) noexcept : gate_(std::exchange(other.gate_, nullptr)) {}
        SealedStoreGrant& operator=(SealedStoreGrant&&) = delete;
        ~SealedStoreGrant() {
            if (gate_) {
                if (!authority()) std::terminate();
                decide(*gate_, PairDecision::Aborted);
            }
        }

        // Before calling, the authority has already staged its exact
        // bounded journal group and transition. publish must neither
        // allocate nor wait for a worker. If it returns false it has made
        // no trace record visible. Once it returns true there is no
        // second, fallible arm/grant check before making the writes legal.
        template<typename Publish>
            requires std::is_nothrow_invocable_r_v<bool, Publish>
        bool publish(Publish&& publish) noexcept {
            if (!authority()) return false;
            auto* gate = std::exchange(gate_, nullptr); // Consume before any publisher code.
            const bool accepted = std::invoke(std::forward<Publish>(publish));
            decide(*gate, accepted ? PairDecision::Committed : PairDecision::Aborted);
            return accepted;
        }

    private:
        friend class PrivateHeapReadGate;
        explicit SealedStoreGrant(PrivateHeapReadGate& gate) noexcept : gate_(&gate) {}
        bool authority() const noexcept { return gate_ && gate_->authority_ == std::this_thread::get_id(); }
        static void decide(PrivateHeapReadGate& gate, PairDecision result) noexcept {
            // Only this move-only token can leave Sealed. In particular a
            // pending provider/worker/collector/stop cannot break the seal.
            gate.pair_decision_.store(result, std::memory_order_release);
        }
        PrivateHeapReadGate* gate_;
    };

    [[nodiscard]] std::optional<SealedStoreGrant> seal_prepared_pair() noexcept {
        if (!can_decide_prepared_pair()) return {};
        auto expected = PairDecision::Open;
        if (!pair_decision_.compare_exchange_strong(expected, PairDecision::Sealed, std::memory_order_acq_rel)) return {};
        return SealedStoreGrant(*this);
    }

    // Leave the unrecorded path at its original single decision. It
    // cannot bypass a different authority's already acquired seal.
    bool grant_prepared_pair() {
        if (!can_decide_prepared_pair()) return false;
        auto expected = PairDecision::Open;
        return pair_decision_.compare_exchange_strong(expected, PairDecision::Committed, std::memory_order_acq_rel);
    }

    bool abort_prepared_pair() {
        if (!disjoint_ || std::this_thread::get_id() != authority_) return false;
        auto expected = PairDecision::Open;
        return pair_decision_.compare_exchange_strong(expected, PairDecision::Aborted, std::memory_order_acq_rel);
    }

    // The publisher retains all original roots until begin has succeeded.
    // Packet correctness is the caller's responsibility; insufficient or
    // physically invalid views must not permit collection.
    bool begin(std::size_t worker, const Claim& claim, std::span<const ManagedRoot> complete) {
        if (complete.size() > root_capacity || !current(worker, claim)) return false;
        if (write_ || disjoint_) {
            const auto lane = writer_lane(claim);
            if (!lane) return false;
            if (disjoint_) {
                const auto& permit = (*disjoint_)[*lane];
                if (permit.handoff && permit.handoff->to != worker) return false;
                if (!contains_root(complete, permit.receiver) ||
                    (permit.second_receiver && !contains_root(complete, *permit.second_receiver))) return false;
                for (std::size_t i = 0; i < disjoint_->size(); ++i) {
                    if (i == *lane) continue;
                    const auto& peer = (*disjoint_)[i];
                    if (std::ranges::any_of(complete, [&](const auto& root) {
                        return root.handle == peer.receiver.handle ||
                            (peer.second_receiver && root.handle == peer.second_receiver->handle);
                    })) return false;
                }
                std::lock_guard lock(phase_mutex_);
                if (disjoint_closed_) return false;
            }
        }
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
            if (stopped_ || pending_ || disjoint_closed_) return std::nullopt;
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
        if (write_ || disjoint_) return std::nullopt;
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
        if (write_ || disjoint_ || !claim.immediately_after(parked.claim_) || !current(worker, claim) ||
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
        if (stopped_ || pending_ || write_ || (disjoint_ &&
            ((*disjoint_)[0].handoff || (*disjoint_)[0].receiver.kind == EntryKind::Object))) return std::nullopt;
        pending_ = roots_.request();
        if (pending_ && disjoint_) disjoint_closed_ = true;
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
    // destruct a packet behind a live owner. Stop before sealing wins and
    // denies that cohort; after sealing it cannot revoke a live grant or
    // publish on the owner's behalf. Destroy only after all owner tokens,
    // workers and collectors return. Abandoned parked packets are held until stop.
    void stop() {
        std::lock_guard lock(phase_mutex_);
        stopped_ = true;
        if (disjoint_) {
            auto expected = PairDecision::Open;
            pair_decision_.compare_exchange_strong(expected, PairDecision::Aborted, std::memory_order_acq_rel);
        }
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
        if (write_ || disjoint_ || !scalar_wide_array(type)) return {};
        const auto root = std::ranges::find_if(packet(worker), [&](const ManagedRoot& root) {
            return root.handle == handle && root.heap_type == type && root.kind == EntryKind::Array;
        });
        if (root == packet(worker).end() || !root->matches_live(heap)) return {};
        const auto entry = heap.find(handle);
        if (heap.declared_width(entry) != ElementWidth::W8) return {};
        if (index >= heap.length(entry)) return {Status::Bounds, 0};
        return {Status::Read, heap.element(entry, static_cast<std::size_t>(index))};
    }

    std::optional<std::size_t> writer_lane(const Claim& claim) const {
        if (write_ && claim.initial_tenure() && claim.task() == write_->ticket) return 0;
        if (disjoint_) {
            for (std::size_t i = 0; i < disjoint_->size(); ++i) {
                const auto& permit = (*disjoint_)[i];
                if (claim.task() == permit.ticket &&
                    (permit.handoff ? claim == permit.handoff->selected : claim.initial_tenure())) return i;
            }
        }
        return std::nullopt;
    }

    // Checked once at construction, while both exact next owners await
    // admission and no mutable loan exists. Later tenure mismatches are
    // denied by writer_lane/current, not by a mutable grant table.
    bool validate_prearm_handoffs() {
        if (!disjoint_) return false;
        if (disjoint_->size() != 2)
            return std::ranges::none_of(*disjoint_, [](const auto& permit) { return permit.handoff.has_value(); });
        const auto& a = (*disjoint_)[0].handoff;
        const auto& b = (*disjoint_)[1].handoff;
        if (!a && !b) return true;
        if (!a || !b || a->from != b->to || b->from != a->to) return false;
        for (const auto& permit : *disjoint_) {
            const auto& move = *permit.handoff;
            if (move.from >= 2 || move.to >= 2 || move.from == move.to ||
                !move.retired.initial_tenure() || move.retired.task() != permit.ticket ||
                !move.selected.immediately_after(move.retired) ||
                scheduler_.owns_claim(move.from, move.retired) || scheduler_.owns_claim(move.to, move.retired) ||
                !scheduler_.owns_claim(move.to, move.selected)) return false;
        }
        return true;
    }

    struct Range {
        std::uintptr_t first;
        std::uintptr_t end;
    };

    std::optional<Range> physical_region_range(const WideStorePermit& proof) const {
        const Heap& heap = heap_;
        const auto& root = proof.receiver;
        if (root.kind != EntryKind::Array || !scalar_wide_array(root.heap_type) ||
            proof.second_field || proof.second_receiver || !root.matches_live(heap)) return std::nullopt;
        const auto ref = heap.find(root.handle);
        if (!heap.in_region(ref) || heap.declared_width(ref) != ElementWidth::W8) return std::nullopt;
        const auto view = heap.elements(ref);
        if (view.width != ElementWidth::W8 || proof.index >= view.length) return std::nullopt;
        const auto first = reinterpret_cast<std::uintptr_t>(view.data);
        if (view.length > (std::numeric_limits<std::uintptr_t>::max() - first) / 8)
            return std::nullopt;
        return Range{first, first + view.length * 8};
    }

    static bool same_root(const ManagedRoot& a, const ManagedRoot& b) noexcept {
        return a.handle == b.handle && a.heap_type == b.heap_type && a.kind == b.kind;
    }

    static bool contains_root(std::span<const ManagedRoot> roots, const ManagedRoot& expected) noexcept {
        return std::ranges::any_of(roots, [&](const auto& root) { return same_root(root, expected); });
    }

    std::optional<Heap::Ref> physical_scalar_object(const ManagedRoot& root, std::uint64_t index) const {
        const Heap& heap = heap_;
        if (root.kind != EntryKind::Object || root.heap_type >= layouts_.size() ||
            !root.matches_live(heap)) return {};
        const auto ref = heap.find(root.handle);
        const auto& layout = layouts_[root.heap_type];
        if (heap.in_region(ref) || heap.has_published_storage(ref) ||
            index >= layout.fields.size() || layout.fields.size() != heap.field_count(ref) ||
            layout.fields.size() > 32) return {};
        for (const auto field : layout.fields) {
            if (field >= types_.size()) return {};
            const auto& value = types_[field];
            if (value.kind != nvr::TypeKind::Bool &&
                ((value.kind != nvr::TypeKind::Signed && value.kind != nvr::TypeKind::Unsigned) ||
                 !value.width || value.width > 64)) return {};
        }
        return ref;
    }

    static std::size_t checked_store_width(std::span<const WideStorePermit> stores) {
        if (stores.size() < 2 || stores.size() > maximum_store_width ||
            (stores.size() != 2 && stores.front().receiver.kind != EntryKind::Object))
            throw std::invalid_argument("invalid native store cohort width");
        return stores.size();
    }

    bool validate_disjoint() const {
        if (!disjoint_ || heap_.has_storage_aliases()) return false;
        const auto& stores = *disjoint_;
        if (stores.front().receiver.kind == EntryKind::Object) {
            std::array<std::array<std::optional<Heap::Ref>, 2>, maximum_store_width> physical{};
            for (std::size_t i = 0; i < stores.size(); ++i) {
                const auto& permit = stores[i];
                if (permit.handoff || permit.ticket.incarnation != stores.front().ticket.incarnation ||
                    (permit.second_receiver && (!permit.second_field ||
                                                permit.second_receiver->handle == permit.receiver.handle)))
                    return false;
                physical[i][0] = physical_scalar_object(permit.receiver, permit.index);
                if (!physical[i][0]) return false;
                if (permit.second_field) {
                    physical[i][1] = physical_scalar_object(permit.second_receiver.value_or(permit.receiver),
                                                           permit.second_field->index);
                    if (!physical[i][1] ||
                        (permit.second_receiver && physical[i][0] == physical[i][1]) ||
                        (!permit.second_receiver && permit.index == permit.second_field->index)) return false;
                }
                for (std::size_t j = 0; j < i; ++j) {
                    if (permit.ticket == stores[j].ticket || permit.ticket.payload == stores[j].ticket.payload)
                        return false;
                    for (const auto& own : physical[i])
                        for (const auto& peer : physical[j])
                            if (own && peer && *own == *peer) return false;
                }
            }
            return true;
        }
        if (stores.size() != 2) return false;
        const auto& a = stores[0];
        const auto& b = stores[1];
        if (a.ticket == b.ticket || a.ticket.incarnation != b.ticket.incarnation ||
            a.ticket.payload == b.ticket.payload || a.receiver.handle == b.receiver.handle ||
            a.receiver.kind != b.receiver.kind) return false;
        const auto x = physical_region_range(a), y = physical_region_range(b);
        return x && y && (x->end <= y->first || y->end <= x->first);
    }

    Store prepare_field_store(const Worker& worker, std::uint64_t handle, std::uint32_t layout,
                              FieldWord first, std::optional<FieldWord> second,
                              std::optional<ManagedRoot> second_receiver, std::optional<ArmedStore>& arm) {
        if (!worker.claim || !disjoint_) return Store::Refused;
        const auto i = writer_lane(*worker.claim);
        if (!i || std::exchange(spent_[*i], true)) return Store::Refused;
        const auto& proof = (*disjoint_)[*i];
        if (proof.receiver.kind != EntryKind::Object || proof.receiver.handle != handle ||
            proof.receiver.heap_type != layout || proof.index != first.index || proof.bits != first.bits ||
            proof.second_field != second || proof.second_receiver.has_value() != second_receiver.has_value() ||
            (second_receiver && !same_root(*proof.second_receiver, *second_receiver)) ||
            !validate_disjoint() || pair_decision_.load(std::memory_order_acquire) != PairDecision::Open ||
            !contains_root(packet(worker), proof.receiver) ||
            (second_receiver && !contains_root(packet(worker), *second_receiver))) return Store::Refused;
        const auto ref = physical_scalar_object(proof.receiver, first.index);
        if (!ref) return Store::Refused;
        std::optional<ArmedStore::Field> extra;
        if (second) {
            const auto target = physical_scalar_object(second_receiver.value_or(proof.receiver), second->index);
            if (!target) return Store::Refused;
            extra = ArmedStore::Field{*target, *second};
        }
        arm = ArmedStore{*ref, first.index, first.bits, EntryKind::Object, extra};
        pair_ready_.fetch_or(1U << *i, std::memory_order_acq_rel);
        return Store::Prepared;
    }

    Store prepare_wide_store(const Worker& worker, std::uint64_t handle, std::uint32_t type,
                             std::uint64_t index, std::uint64_t bits, std::optional<ArmedStore>& arm) {
        // Physical buffers were sealed before either claim was admitted.
        // Each immutable selected claim is the sole writer of its own
        // spent flag and disjoint buffer; no aggregate counter is mutated.
        if (!worker.claim) return Store::Refused;
        const auto i = writer_lane(*worker.claim);
        if (!i || std::exchange(spent_[*i], true)) return Store::Refused;
        const auto& proof = write_ ? *write_ : (*disjoint_)[*i];
        const auto& expected = proof.receiver;
        if (handle != expected.handle || type != expected.heap_type || expected.kind != EntryKind::Array ||
            index != proof.index || bits != proof.bits || proof.second_field || proof.second_receiver ||
            !scalar_wide_array(type) ||
            heap_.has_storage_aliases() || (disjoint_ && (!validate_disjoint() ||
                pair_decision_.load(std::memory_order_acquire) != PairDecision::Open))) return Store::Refused;
        if (!std::ranges::any_of(packet(worker), [&](const auto& root) {
                return root.handle == handle && root.heap_type == type && root.kind == expected.kind;
            }) || !expected.matches_live(heap_)) return Store::Refused;
        const auto entry = heap_.find(handle);
        if (!heap_.in_region(entry) || heap_.declared_width(entry) != ElementWidth::W8 ||
            heap_.elements(entry).width != ElementWidth::W8) return Store::Refused;
        if (index >= heap_.length(entry)) return Store::Bounds;
        arm = ArmedStore{entry, index, bits};
        if (disjoint_) pair_ready_.fetch_or(1U << *i, std::memory_order_acq_rel);
        return Store::Prepared;
    }

    bool can_decide_prepared_pair() const noexcept {
        return disjoint_ && std::this_thread::get_id() == authority_ &&
            pair_ready_.load(std::memory_order_acquire) == ((1U << disjoint_->size()) - 1);
    }

    void abandon_armed_store() noexcept {
        auto expected = PairDecision::Open;
        if (!pair_decision_.compare_exchange_strong(expected, PairDecision::Aborted, std::memory_order_acq_rel) &&
            (expected == PairDecision::Sealed || expected == PairDecision::Committed)) std::terminate();
    }

    Heap& heap_;
    ParallelWorkers& scheduler_;
    const std::vector<nvr::Type> types_;
    const std::span<const nvr::Layout> layouts_;
    std::vector<Worker> workers_;
    RendezvousRoots roots_;
    std::mutex phase_mutex_;
    // The collector always takes exclusive ownership after root rendezvous.
    std::shared_mutex heap_mutex_;
    const ReaderMode mode_;
    const std::optional<WideStorePermit> write_;
    const std::optional<std::vector<WideStorePermit>> disjoint_;
    std::array<bool, maximum_store_width> spent_{};
    const std::thread::id authority_ = std::this_thread::get_id();
    std::atomic<unsigned> pair_ready_ = 0;
    std::atomic<PairDecision> pair_decision_ = PairDecision::Open;
    bool disjoint_closed_ = false; // Under phase_mutex_; a stop never rearms writes.
    std::optional<Epoch> pending_;
    bool collecting_ = false;
    bool stopped_ = false;
};

} // namespace neura::nvm
