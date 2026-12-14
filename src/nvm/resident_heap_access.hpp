#pragma once

#include "heap_roots.hpp"
#include "nvr/image.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>

namespace neura::nvm {

// One authority and a fixed-capacity set of enrolled residents for one run. A real frame loan
// excludes authority heap access even before the worker claims it and after
// the worker returns it: only the authority can restore its original frame and
// retire custody. The distinct detached mode lets only copied typed scalars
// cross the worker boundary and has no access to frame or heap storage.
//
// This is an admission guard, not a scheduler or collector. The embedding
// must use verified runnable/claim and frame epochs, enforce heap admission
// before effects, restore physically moved frames before retiring frame loans,
// and join its enrolled worker before destroying the guard.
class ResidentHeapAccess {
    enum class Kind : std::uint8_t { Frame, Detached };
    enum class Phase : std::uint8_t { Idle, Offered, Owned, Returned };

public:
    static constexpr std::size_t max_workers = 8;
    using FrameMask = std::uint8_t;
    static_assert(max_workers <= std::numeric_limits<FrameMask>::digits);
    static constexpr std::size_t max_operands = 128;

    struct Source {
        std::uint64_t task;
        std::uint64_t queue_generation;
        std::uint64_t frame_epoch;
        std::uint32_t function;
        std::uint32_t block;
        bool operator==(const Source&) const = default;
    };

    struct Scalar {
        nvr::Type type;
        std::uint64_t bits;
    };

    template<Kind kind>
    class Ticket {
    public:
        Source source() const noexcept { return source_; }
        bool operator==(const Ticket&) const = default;

    private:
        friend class ResidentHeapAccess;
        Ticket(std::uint64_t run, std::uint64_t serial, std::size_t worker, Source source) noexcept
            : run_(run), serial_(serial), source_(source), worker_(worker) {}
        std::uint64_t run_, serial_;
        Source source_;
        std::size_t worker_;
    };

    using FrameTicket = Ticket<Kind::Frame>;
    using DetachedTicket = Ticket<Kind::Detached>;

    struct FrameOffer {
        std::size_t worker;
        Source source;
    };

    // Caller may copy the closed set as an exact receipt. Individual frame
    // capabilities are indexed in offer order; only the complete receipt
    // can revoke or retire a native batch.
    class FrameBatch {
    public:
        std::size_t size() const noexcept { return count_; }
        const FrameTicket& at(std::size_t i) const noexcept {
            if (i >= count_ || !tickets_[i]) std::terminate();
            return *tickets_[i];
        }

    private:
        friend class ResidentHeapAccess;
        FrameBatch() = default;
        std::array<std::optional<FrameTicket>, max_workers> tickets_{};
        std::size_t count_ = 0;
        FrameMask mask_ = 0;
        bool compatibility_pair_ = false;
    };

    class HeapAccess {
    public:
        HeapAccess(const HeapAccess&) = delete;
        HeapAccess& operator=(const HeapAccess&) = delete;
        HeapAccess(HeapAccess&& other) noexcept : owner_(std::exchange(other.owner_, nullptr)) {}
        HeapAccess& operator=(HeapAccess&&) = delete;
        ~HeapAccess() { if (owner_) owner_->end_heap(); }

    private:
        friend class ResidentHeapAccess;
        explicit HeapAccess(ResidentHeapAccess& owner) noexcept : owner_(&owner) {}
        ResidentHeapAccess* owner_;
    };

    // Fixed scalar object-field loads, only during the exact physical
    // frame loan. The authority still owns the complete rooted frame
    // publication, establishes its logical Claim, and must not access or
    // collect the heap while the loan is live.
    struct ScalarFieldResult {
        enum class Kind : std::uint8_t { Refused, Uninitialized, Read } kind = Kind::Refused;
        std::uint64_t bits = 0;
        bool operator==(const ScalarFieldResult&) const = default;
    };
    inline static constexpr std::size_t scalar_field_window = 4;
    struct ScalarFieldCell { std::uint32_t field; nvr::Type type; };
    struct ScalarFieldOffer {
        FrameOffer frame;
        ManagedRoot root;
        std::uint32_t field;
        nvr::Type type;
        std::array<ScalarFieldCell, scalar_field_window - 1> suffix{};
        std::uint8_t count = 1; // First field plus a bounded same-backing suffix.
    };

    // The only worker API for paired managed reads. Its lifetime is nested
    // within a physical FrameAccess on the same resident thread; returning
    // the frame first is an invariant violation. No Heap, Ref, pointer or
    // callable is exposed. Reading uses no arbiter lock after admission.
    class ScalarFieldBorrow {
    public:
        ScalarFieldBorrow(const ScalarFieldBorrow&) = delete;
        ScalarFieldBorrow& operator=(const ScalarFieldBorrow&) = delete;
        ScalarFieldBorrow(ScalarFieldBorrow&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)), ticket_(other.ticket_), thread_(other.thread_),
              heap_(other.heap_), root_(other.root_), fields_(other.fields_), count_(other.count_), next_(other.next_) {}
        ScalarFieldBorrow& operator=(ScalarFieldBorrow&&) = delete;
        ~ScalarFieldBorrow() { if (owner_) owner_->release_paired_field(ticket_); }

        ScalarFieldResult read() noexcept {
            if (!owner_ || thread_ != std::this_thread::get_id() || next_ >= count_) return {};
            const auto result = load_scalar_field(*heap_, root_, fields_[next_++]);
            if (result.kind != ScalarFieldResult::Kind::Read) next_ = count_;
            return result;
        }

    private:
        friend class ResidentHeapAccess;
        ScalarFieldBorrow(ResidentHeapAccess& owner, const FrameTicket& ticket,
                          const Heap& heap, ManagedRoot root,
                          const std::array<std::uint32_t, scalar_field_window>& fields, std::size_t count) noexcept
            : owner_(&owner), ticket_(ticket), thread_(std::this_thread::get_id()),
              heap_(&heap), root_(root), fields_(fields), count_(count) {}
        ResidentHeapAccess* owner_;
        FrameTicket ticket_;
        std::thread::id thread_;
        const Heap* heap_;
        ManagedRoot root_;
        std::array<std::uint32_t, scalar_field_window> fields_;
        std::size_t count_, next_ = 0;
    };

    class PinnedScalarField {
    public:
        PinnedScalarField(const PinnedScalarField&) = delete;
        PinnedScalarField& operator=(const PinnedScalarField&) = delete;
        PinnedScalarField(PinnedScalarField&& other) noexcept
            : heap_(std::exchange(other.heap_, nullptr)), ticket_(other.ticket_),
              root_(other.root_), field_(other.field_) {}
        PinnedScalarField& operator=(PinnedScalarField&&) = delete;

    private:
        friend class ResidentHeapAccess;
        PinnedScalarField(const Heap& heap, const FrameTicket& ticket, ManagedRoot root, std::uint32_t field) noexcept
            : heap_(&heap), ticket_(ticket), root_(root), field_(field) {}
        const Heap* heap_; // Never exposed or carried beyond the scoped load.
        FrameTicket ticket_;
        ManagedRoot root_;
        std::uint32_t field_;
    };

    class FrameAccess {
    public:
        FrameAccess(const FrameAccess&) = delete;
        FrameAccess& operator=(const FrameAccess&) = delete;
        FrameAccess(FrameAccess&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)), worker_(other.worker_),
              field_attempted_(other.field_attempted_) {}
        FrameAccess& operator=(FrameAccess&&) = delete;
        ~FrameAccess() { if (owner_) owner_->return_worker(worker_, Kind::Frame); }

        std::optional<ScalarFieldBorrow> borrow_paired_scalar_field() {
            if (!owner_ || std::exchange(field_attempted_, true)) return {};
            return owner_->borrow_paired_field(worker_);
        }

        ScalarFieldResult read_scalar_field(PinnedScalarField& permit) {
            if (!owner_ || std::exchange(field_attempted_, true)) return {};
            return owner_->read_scalar_field(worker_, permit);
        }

    private:
        friend class ResidentHeapAccess;
        FrameAccess(ResidentHeapAccess& owner, std::size_t worker) noexcept : owner_(&owner), worker_(worker) {}
        ResidentHeapAccess* owner_;
        std::size_t worker_;
        bool field_attempted_ = false;
    };

    class DetachedWork {
    public:
        DetachedWork(const DetachedWork&) = delete;
        DetachedWork& operator=(const DetachedWork&) = delete;
        DetachedWork(DetachedWork&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)), owned_(other.owned_), size_(other.size_) {
            other.size_ = 0;
        }
        DetachedWork& operator=(DetachedWork&&) = delete;
        ~DetachedWork() { if (owner_) owner_->return_worker(0, Kind::Detached); }

        std::span<const Scalar> operands() const noexcept { return std::span(owned_).first(size_); }

    private:
        friend class ResidentHeapAccess;
        DetachedWork(ResidentHeapAccess& owner, const std::array<Scalar, max_operands>& words,
                     std::size_t size) noexcept : owner_(&owner), owned_(words), size_(size) {}
        ResidentHeapAccess* owner_;
        std::array<Scalar, max_operands> owned_;
        std::size_t size_;
    };

    class Enrollment {
    public:
        Enrollment(const Enrollment&) = delete;
        Enrollment& operator=(const Enrollment&) = delete;
        Enrollment(Enrollment&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)), worker_(other.worker_) {}
        Enrollment& operator=(Enrollment&&) = delete;
        ~Enrollment() { if (owner_) owner_->retire_worker(worker_); }

        std::optional<FrameAccess> claim(const FrameTicket& exact) {
            return owner_ ? owner_->claim_frame(worker_, exact) : std::nullopt;
        }
        std::optional<DetachedWork> claim(const DetachedTicket& exact) {
            return owner_ ? owner_->claim_detached(worker_, exact) : std::nullopt;
        }

    private:
        friend class ResidentHeapAccess;
        Enrollment(ResidentHeapAccess& owner, std::size_t worker) noexcept : owner_(&owner), worker_(worker) {}
        ResidentHeapAccess* owner_;
        std::size_t worker_;
    };

    explicit ResidentHeapAccess(std::size_t width = 1)
        : width_(checked_width(width)), run_(reserve_run()), authority_(std::this_thread::get_id()) {}
    ResidentHeapAccess(const ResidentHeapAccess&) = delete;
    ResidentHeapAccess& operator=(const ResidentHeapAccess&) = delete;

    // Called once by each real worker during its private startup handshake.
    // One physical thread cannot occupy two indices.
    std::optional<Enrollment> enroll_worker(std::size_t index = 0) {
        std::lock_guard lock(mutex_);
        const auto caller = std::this_thread::get_id();
        if (index >= width_ || closed_ || !run_ || caller == authority_ || heap_depth_ || !idle())
            return std::nullopt;
        auto& slot = workers_[index];
        if (slot.ever_enrolled) return std::nullopt;
        for (const auto& other : workers_)
            if (other.thread == caller) return std::nullopt;
        slot.thread = caller;
        slot.ever_enrolled = true;
        return Enrollment(*this, index);
    }

    // Canonical allocation and nested collection can each hold one guard.
    // No authority heap effect can begin while EITHER frame slot is live.
    std::optional<HeapAccess> try_heap() {
        std::lock_guard lock(mutex_);
        if (!authority_thread() || closed_ || heap_depth_ == std::numeric_limits<std::size_t>::max())
            return std::nullopt;
        for (const auto& slot : workers_)
            if (slot.phase != Phase::Idle && slot.kind == Kind::Frame) return std::nullopt;
        ++heap_depth_;
        return HeapAccess(*this);
    }

    std::optional<FrameTicket> offer_frame(Source source) {
        std::lock_guard lock(mutex_);
        if (width_ != 1 || heap_depth_ || !offerable(0, source, 1)) return std::nullopt;
        publish(0, Kind::Frame, source);
        return frame_ticket(0);
    }

    // Mint before moving the authority frame, using its actual packet root.
    // Type equality here concerns only bool/fixed integer descriptors; no
    // reference result or arbitrary lookup can become a worker read.
    std::optional<PinnedScalarField> bind_scalar_field(const FrameTicket& exact, const Heap& heap,
            const nvr::Image& image, ManagedRoot root, std::uint32_t field, const nvr::Type& expected) {
        std::lock_guard lock(mutex_);
        if (!authority_thread() || frame_batch_ || heap_depth_ || !matches(exact) ||
            workers_[exact.worker_].phase != Phase::Offered ||
            !valid_scalar_field(heap, image, root, field, expected))
            return {};
        return PinnedScalarField(heap, exact, root, field);
    }

    // All-or-none immutable read capability for two genuinely distinct
    // live object entries. The caller's two complete typed root packets
    // and strict logical claims already belong to these exact frame epochs.
    // Retained backings are outside this cut; unrelated aliases do not
    // matter because this arbiter excludes all heap writers and reclamation
    // throughout the atomic offer, borrow, and restored retirement.
    std::optional<FrameBatch> offer_scalar_field_pair(const std::array<ScalarFieldOffer, 2>& requested,
            const Heap& heap, const nvr::Image& image) {
        std::lock_guard lock(mutex_);
        if (!authority_thread() || width_ != 2 || closed_ || heap_depth_ || frame_batch_ || !idle() ||
            requested[0].root.handle == requested[1].root.handle)
            return {};
        for (const auto& candidate : requested) {
            if (!candidate.count || candidate.count > scalar_field_window ||
                !valid_scalar_field(heap, image, candidate.root, candidate.field, candidate.type)) return {};
            for (const auto& cell : std::span(candidate.suffix).first(candidate.count - 1))
                if (!valid_scalar_field(heap, image, candidate.root, cell.field, cell.type)) return {};
        }
        if (heap.find(requested[0].root.handle) == heap.find(requested[1].root.handle)) return {};
        const std::array offers{requested[0].frame, requested[1].frame};
        auto batch = offer_frame_batch_locked(offers, false);
        if (!batch) return {};
        for (const auto& candidate : requested) {
            auto& permit = paired_fields_[candidate.frame.worker];
            permit = {&heap, candidate.root, {candidate.field}, candidate.count, false};
            for (std::size_t i = 1; i < candidate.count; ++i) permit.fields[i] = candidate.suffix[i - 1].field;
        }
        return batch;
    }

    // Atomically publish all exact offers, or none. No record, slot
    // serial, or heap authority changes if even the last offer is invalid.
    std::optional<FrameBatch> offer_frame_batch(std::span<const FrameOffer> offers) {
        std::lock_guard lock(mutex_);
        return offer_frame_batch_locked(offers, false);
    }

    // The compatibility wrapper preserves the prior index/order protocol
    // for existing standalone two-frame users. New users carry FrameBatch.
    std::optional<std::array<FrameTicket, 2>> offer_frame_pair(const std::array<Source, 2>& sources) {
        const std::array offers{FrameOffer{0, sources[0]}, FrameOffer{1, sources[1]}};
        std::lock_guard lock(mutex_);
        if (width_ != 2) return std::nullopt;
        const auto batch = offer_frame_batch_locked(offers, true);
        if (!batch) return std::nullopt;
        return std::array{batch->at(0), batch->at(1)};
    }

    // A solo frame remains independent of batch custody, including a
    // partially returned set. Wider guards do not imply a wider VM mode.
    std::optional<FrameTicket> offer_solo_frame(std::size_t index, Source source) {
        std::lock_guard lock(mutex_);
        if (width_ == 1 || index >= width_ || heap_depth_ || frame_batch_ || !idle() ||
            !offerable(index, source, 1)) return std::nullopt;
        publish(index, Kind::Frame, source);
        return frame_ticket(index);
    }

    bool retire_solo_frame(const FrameTicket& exact) {
        std::lock_guard lock(mutex_);
        if (width_ == 1 || !authority_thread() || frame_batch_ || !matches(exact) ||
            workers_[exact.worker_].phase != Phase::Returned) return false;
        for (std::size_t i = 0; i < width_; ++i)
            if (i != exact.worker_ && workers_[i].phase != Phase::Idle) return false;
        workers_[exact.worker_].phase = Phase::Idle;
        return true;
    }

    // Caller must physically restore the original frame(s) and retire the
    // corresponding root packet(s) before giving up heap exclusion.
    bool retire_frame(const FrameTicket& exact) {
        return width_ == 1 && settle(exact, Phase::Returned);
    }

    // Returned/revoked members still pin the entire authority until
    // every loan and exact root publication has actually been restored.
    bool retire_frame_batch(const FrameBatch& exact) {
        std::lock_guard lock(mutex_);
        return retire_frame_batch_locked(exact);
    }

    bool retire_frame_pair(const std::array<FrameTicket, 2>& exact) {
        std::lock_guard lock(mutex_);
        if (width_ != 2 || !compatibility_pair_ || exact[0].worker_ != 0 || exact[1].worker_ != 1)
            return false;
        FrameBatch batch;
        batch.count_ = exact.size();
        batch.mask_ = 3;
        batch.compatibility_pair_ = true;
        for (std::size_t i = 0; i < exact.size(); ++i) batch.tickets_[i] = exact[i];
        return retire_frame_batch_locked(batch);
    }

    // Must run before submission or after the physical workers drain.
    // The single locked transaction refuses if any member is still Owned;
    // otherwise every outstanding Offered member becomes Returned, without
    // reopening heap admission. Already Returned members are unchanged.
    bool revoke_unclaimed_frame_batch(const FrameBatch& exact) {
        std::lock_guard lock(mutex_);
        if (!matches_frame_batch_locked(exact)) return false;
        for (std::size_t i = 0; i < exact.count_; ++i) {
            const auto phase = workers_[exact.at(i).worker_].phase;
            if (phase != Phase::Offered && phase != Phase::Returned) return false;
        }
        for (std::size_t i = 0; i < exact.count_; ++i)
            workers_[exact.at(i).worker_].phase = Phase::Returned;
        return true;
    }

    // Preserve single-frame and old compatibility-pair revocation only.
    // A new batch cannot be fractured by handing out individual tickets.
    bool revoke_offered_frame(const FrameTicket& exact) {
        std::lock_guard lock(mutex_);
        if (!authority_thread() || (frame_batch_ && !compatibility_pair_) ||
            !matches(exact) || workers_[exact.worker_].phase != Phase::Offered) return false;
        workers_[exact.worker_].phase = Phase::Returned;
        return true;
    }

    // Authority supplies type and initialization provenance from the loaded
    // image; no reference, float lane or composite word can enter the slot.
    // The canonical turn keeps the actual frame and logical claim. The
    // speculative worker may only compute from the sealed scalar copy.
    std::optional<DetachedTicket> offer_detached(std::uint64_t authority_task, Source source,
                                                  std::span<const Scalar> operands) {
        if (width_ != 1 || !authority_thread() || !source.task || source.task == authority_task || operands.size() > max_operands)
            return std::nullopt;
        std::array<Scalar, max_operands> normalized{};
        for (std::size_t i = 0; i < operands.size(); ++i) {
            const auto& operand = operands[i];
            const auto kind = operand.type.kind;
            const auto width = operand.type.width;
            if (operand.type.reference) return std::nullopt;
            if (kind == nvr::TypeKind::Bool) {
                if (width || operand.bits > 1) return std::nullopt;
                normalized[i] = operand;
            } else {
                if ((kind != nvr::TypeKind::Signed && kind != nvr::TypeKind::Unsigned) || !width || width > 64)
                    return std::nullopt;
                const auto mask = width == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << width) - 1;
                normalized[i] = {operand.type, operand.bits & mask};
            }
        }
        std::lock_guard lock(mutex_);
        if (!offerable(0, source, 1)) return std::nullopt;
        publish(0, Kind::Detached, source);
        words_ = normalized;
        word_count_ = operands.size();
        return DetachedTicket(run_, workers_[0].serial, 0, source);
    }

    // Returns admission to the caller to consider pure results only after
    // checking its *current* canonical source. This never commits a frame or
    // a bytecode effect; the parent scheduler has to validate the result and
    // its normal budgets/operation semantics before writing anything.
    bool accept_detached(const DetachedTicket& exact, Source current) {
        if (current != exact.source()) return false;
        return settle(exact, Phase::Returned);
    }
    bool discard_detached(const DetachedTicket& exact) { return settle(exact, Phase::Returned); }
    bool withdraw_detached(const DetachedTicket& exact) { return settle(exact, Phase::Offered); }

    bool owns_authority_thread() const noexcept { return authority_thread(); }

    // Lets exclusive teardown verify safe disconnection even if the
    // owner moves an already-quiescent object to its destruction thread.
    bool quiescent_after_worker_exit() {
        std::lock_guard lock(mutex_);
        if (heap_depth_ || !idle()) return false;
        for (const auto& slot : workers_)
            if (slot.thread != std::thread::id{}) return false;
        return true;
    }

    bool close() {
        std::lock_guard lock(mutex_);
        if (!authority_thread() || closed_ || heap_depth_ || !idle()) return false;
        closed_ = true;
        return true;
    }

private:
    struct WorkerSlot {
        std::thread::id thread;
        std::uint64_t serial = 0;
        Source source{};
        Kind kind = Kind::Frame;
        Phase phase = Phase::Idle;
        bool ever_enrolled = false;
    };

    static std::size_t checked_width(std::size_t width) {
        if (width == 0 || width > max_workers)
            throw std::invalid_argument("resident heap access worker width is outside its bounded capacity");
        return width;
    }

    std::optional<FrameAccess> claim_frame(std::size_t index, const FrameTicket& exact) {
        std::lock_guard lock(mutex_);
        if (!worker_thread(index) || index != exact.worker_ || !matches(exact) ||
            workers_[index].phase != Phase::Offered) return std::nullopt;
        workers_[index].phase = Phase::Owned;
        return FrameAccess(*this, index);
    }

    static bool valid_scalar_field(const Heap& heap, const nvr::Image& image, ManagedRoot root,
                                   std::uint32_t field, const nvr::Type& expected) noexcept {
        const bool scalar = (expected.kind == nvr::TypeKind::Bool && expected.width == 0) ||
            ((expected.kind == nvr::TypeKind::Signed || expected.kind == nvr::TypeKind::Unsigned) &&
             expected.width > 0 && expected.width <= 64);
        if (!scalar || root.kind != EntryKind::Object || root.heap_type >= image.layouts.size() ||
            !root.matches_live(heap)) return false;
        const auto& fields = image.layouts[root.heap_type].fields;
        const auto ref = heap.find(root.handle);
        return !heap.has_published_storage(ref) && field < fields.size() && field < heap.field_count(ref) && fields[field] < image.types.size() &&
               image.types[fields[field]] == expected;
    }

    static ScalarFieldResult load_scalar_field(const Heap& heap, ManagedRoot root, std::uint32_t field) noexcept {
        // These const Heap paths only inspect the live handle page, object
        // header, initialization word and scalar field. No alias lookup,
        // mark bits, allocation, diagnostics, or writable view participates.
        const auto ref = heap.find(root.handle);
        if (!ref || heap.kind(ref) != EntryKind::Object || heap.type(ref) != root.heap_type ||
            field >= heap.field_count(ref)) return {};
        if (!heap.initialized(ref, field)) return {ScalarFieldResult::Kind::Uninitialized, 0};
        return {ScalarFieldResult::Kind::Read, heap.field(ref, field)};
    }

    ScalarFieldResult read_scalar_field(std::size_t index, PinnedScalarField& permit) {
        std::lock_guard lock(mutex_);
        if (!worker_thread(index) || !permit.heap_ || permit.ticket_.worker_ != index || frame_batch_ ||
            heap_depth_ || !matches(permit.ticket_) || workers_[index].phase != Phase::Owned)
            return {};
        const auto& heap = *std::exchange(permit.heap_, nullptr);
        return load_scalar_field(heap, permit.root_, permit.field_);
    }

    std::optional<ScalarFieldBorrow> borrow_paired_field(std::size_t worker) {
        std::lock_guard lock(mutex_);
        if (width_ != 2 || worker >= paired_fields_.size() || !worker_thread(worker) ||
            !frame_batch_ || heap_depth_ || workers_[worker].phase != Phase::Owned)
            return {};
        auto& permit = paired_fields_[worker];
        if (!permit.heap || permit.borrowed) return {};
        permit.borrowed = true;
        return ScalarFieldBorrow(*this, frame_ticket(worker), *permit.heap, permit.root, permit.fields, permit.count);
    }

    void release_paired_field(const FrameTicket& exact) noexcept {
        std::lock_guard lock(mutex_);
        const auto worker = exact.worker_;
        if (worker >= paired_fields_.size() || !worker_thread(worker) || !matches(exact) ||
            workers_[worker].phase != Phase::Owned || !paired_fields_[worker].borrowed) std::terminate();
        paired_fields_[worker].borrowed = false;
    }

    std::optional<DetachedWork> claim_detached(std::size_t index, const DetachedTicket& exact) {
        std::lock_guard lock(mutex_);
        if (width_ != 1 || index != 0 || !worker_thread(index) || !matches(exact) ||
            workers_[index].phase != Phase::Offered) return std::nullopt;
        workers_[index].phase = Phase::Owned;
        return DetachedWork(*this, words_, word_count_);
    }

    void retire_worker(std::size_t index) noexcept {
        std::lock_guard lock(mutex_);
        if (!worker_thread(index) || workers_[index].phase == Phase::Owned) std::terminate();
        workers_[index].thread = {};
    }

    static std::uint64_t reserve_run() noexcept {
        auto current = next_run_.load(std::memory_order_relaxed);
        while (current != std::numeric_limits<std::uint64_t>::max()) {
            if (next_run_.compare_exchange_weak(current, current + 1, std::memory_order_relaxed))
                return current;
        }
        return 0;
    }

    bool authority_thread() const noexcept { return std::this_thread::get_id() == authority_; }
    bool worker_thread(std::size_t index) const noexcept {
        return index < width_ && std::this_thread::get_id() == workers_[index].thread;
    }

    bool idle() const noexcept {
        for (const auto& slot : workers_)
            if (slot.phase != Phase::Idle) return false;
        return true;
    }

    bool offerable(std::size_t index, Source source, std::uint64_t needed) const noexcept {
        return authority_thread() && !closed_ && workers_[index].thread != std::thread::id{} &&
               workers_[index].phase == Phase::Idle && needed <= std::numeric_limits<std::uint64_t>::max() - serial_ &&
               source.queue_generation && source.frame_epoch &&
               source.function != nvr::absent && source.block != nvr::absent;
    }

    static FrameMask frame_bit(std::size_t index) noexcept { return static_cast<FrameMask>(1U << index); }

    std::optional<FrameBatch> offer_frame_batch_locked(std::span<const FrameOffer> offers, bool legacy) {
        if (offers.size() < 2 || offers.size() > width_ || heap_depth_ || frame_batch_ || !idle()) return {};
        FrameMask mask = 0;
        for (std::size_t i = 0; i < offers.size(); ++i) {
            const auto& item = offers[i];
            if (item.worker >= width_ || (mask & frame_bit(item.worker)) ||
                !offerable(item.worker, item.source, offers.size())) return {};
            for (std::size_t j = 0; j < i; ++j)
                if (offers[j].source.task == item.source.task ||
                    (!legacy && offers[j].source.frame_epoch == item.source.frame_epoch)) return {};
            mask |= frame_bit(item.worker);
        }
        FrameBatch batch;
        batch.mask_ = mask;
        batch.count_ = offers.size();
        batch.compatibility_pair_ = legacy;
        for (std::size_t i = 0; i < offers.size(); ++i) {
            const auto& item = offers[i];
            publish(item.worker, Kind::Frame, item.source);
            batch.tickets_[i] = frame_ticket(item.worker);
        }
        frame_batch_ = mask;
        compatibility_pair_ = legacy;
        return batch;
    }

    bool matches_frame_batch_locked(const FrameBatch& exact) const noexcept {
        if (!authority_thread() || !frame_batch_ || exact.mask_ != frame_batch_ || exact.count_ < 2 ||
            exact.count_ > width_ || exact.compatibility_pair_ != compatibility_pair_) return false;
        FrameMask seen = 0;
        for (std::size_t i = 0; i < exact.count_; ++i) {
            const auto& ticket = exact.at(i);
            if (!matches(ticket) || (seen & frame_bit(ticket.worker_))) return false;
            seen |= frame_bit(ticket.worker_);
        }
        return seen == frame_batch_;
    }

    bool retire_frame_batch_locked(const FrameBatch& exact) noexcept {
        if (!matches_frame_batch_locked(exact)) return false;
        for (std::size_t i = 0; i < exact.count_; ++i)
            if (workers_[exact.at(i).worker_].phase != Phase::Returned) return false;
        for (std::size_t i = 0; i < exact.count_; ++i)
            workers_[exact.at(i).worker_].phase = Phase::Idle;
        paired_fields_ = {};
        frame_batch_ = 0;
        compatibility_pair_ = false;
        return true;
    }

    void publish(std::size_t index, Kind kind, Source source) noexcept {
        auto& slot = workers_[index];
        slot.serial = ++serial_;
        slot.kind = kind;
        slot.source = source;
        slot.phase = Phase::Offered;
    }

    FrameTicket frame_ticket(std::size_t index) const noexcept {
        return FrameTicket(run_, workers_[index].serial, index, workers_[index].source);
    }

    template<Kind kind>
    bool matches(const Ticket<kind>& exact) const noexcept {
        if (exact.run_ != run_ || exact.worker_ >= width_) return false;
        const auto& slot = workers_[exact.worker_];
        return exact.serial_ == slot.serial && exact.source_ == slot.source && slot.kind == kind;
    }

    template<Kind kind>
    bool settle(const Ticket<kind>& exact, Phase needed) {
        std::lock_guard lock(mutex_);
        if (!authority_thread() || !matches(exact) || workers_[exact.worker_].phase != needed) return false;
        workers_[exact.worker_].phase = Phase::Idle;
        word_count_ = 0;
        return true;
    }

    void return_worker(std::size_t index, Kind kind) noexcept {
        std::lock_guard lock(mutex_);
        if (!worker_thread(index)) std::terminate();
        auto& slot = workers_[index];
        if (slot.phase != Phase::Owned || slot.kind != kind ||
            (index < paired_fields_.size() && paired_fields_[index].borrowed)) std::terminate();
        slot.phase = Phase::Returned;
    }

    void end_heap() noexcept {
        std::lock_guard lock(mutex_);
        if (!authority_thread() || !heap_depth_) std::terminate();
        --heap_depth_;
    }

    inline static std::atomic<std::uint64_t> next_run_{1};
    const std::size_t width_;
    const std::uint64_t run_;
    const std::thread::id authority_;
    std::mutex mutex_;
    std::array<WorkerSlot, max_workers> workers_{};
    struct PairField {
        const Heap* heap = nullptr;
        ManagedRoot root{};
        std::array<std::uint32_t, scalar_field_window> fields{};
        std::size_t count = 0;
        bool borrowed = false;
    };
    std::array<PairField, 2> paired_fields_{};
    std::uint64_t serial_ = 0;
    std::size_t heap_depth_ = 0;
    bool closed_ = false, compatibility_pair_ = false;
    FrameMask frame_batch_ = 0;
    std::array<Scalar, max_operands> words_{};
    std::size_t word_count_ = 0;
};

} // namespace neura::nvm
