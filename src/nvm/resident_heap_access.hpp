#pragma once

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

// One authority and at most two enrolled residents for one run. A real frame loan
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
    static constexpr std::size_t max_workers = 2;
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

    class FrameAccess {
    public:
        FrameAccess(const FrameAccess&) = delete;
        FrameAccess& operator=(const FrameAccess&) = delete;
        FrameAccess(FrameAccess&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)), worker_(other.worker_) {}
        FrameAccess& operator=(FrameAccess&&) = delete;
        ~FrameAccess() { if (owner_) owner_->return_worker(worker_, Kind::Frame); }

    private:
        friend class ResidentHeapAccess;
        FrameAccess(ResidentHeapAccess& owner, std::size_t worker) noexcept : owner_(&owner), worker_(worker) {}
        ResidentHeapAccess* owner_;
        std::size_t worker_;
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

    // W2 publishes both exact frame offers under one mutex or publishes
    // neither. Actual scheduler ownership and legal frame selection remain
    // the caller's responsibility; this guard never activates a strict claim.
    std::optional<std::array<FrameTicket, 2>> offer_frame_pair(const std::array<Source, 2>& sources) {
        std::lock_guard lock(mutex_);
        if (width_ != 2 || heap_depth_ || sources[0].task == sources[1].task ||
            !offerable(0, sources[0], 2) || !offerable(1, sources[1], 2)) return std::nullopt;
        publish(0, Kind::Frame, sources[0]);
        publish(1, Kind::Frame, sources[1]);
        pair_live_ = true;
        return std::array{frame_ticket(0), frame_ticket(1)};
    }

    // Width-two mode can also execute one ordinary selected graph. A solo
    // ticket may never be mixed with a partial or returned pair.
    std::optional<FrameTicket> offer_solo_frame(std::size_t index, Source source) {
        std::lock_guard lock(mutex_);
        if (width_ != 2 || index >= width_ || heap_depth_ || pair_live_ || !idle() ||
            !offerable(index, source, 1)) return std::nullopt;
        publish(index, Kind::Frame, source);
        return frame_ticket(index);
    }

    bool retire_solo_frame(const FrameTicket& exact) {
        std::lock_guard lock(mutex_);
        if (width_ != 2 || !authority_thread() || pair_live_ || !matches(exact) ||
            workers_[exact.worker_].phase != Phase::Returned ||
            workers_[1 - exact.worker_].phase != Phase::Idle) return false;
        workers_[exact.worker_].phase = Phase::Idle;
        return true;
    }

    // Caller must physically restore the original frame(s) and retire the
    // corresponding root packet(s) before giving up heap exclusion.
    bool retire_frame(const FrameTicket& exact) {
        return width_ == 1 && settle(exact, Phase::Returned);
    }

    bool retire_frame_pair(const std::array<FrameTicket, 2>& exact) {
        std::lock_guard lock(mutex_);
        if (width_ != 2 || !authority_thread() || !pair_live_ || exact[0].worker_ != 0 || exact[1].worker_ != 1 ||
            workers_[0].phase != Phase::Returned || workers_[1].phase != Phase::Returned ||
            !matches(exact[0]) || !matches(exact[1])) return false;
        workers_[0].phase = workers_[1].phase = Phase::Idle;
        pair_live_ = false;
        return true;
    }

    // Order matters even if submission races cancellation: forbid an
    // unclaimed worker first, then restore the frame and retire the loan.
    bool revoke_offered_frame(const FrameTicket& exact) {
        std::lock_guard lock(mutex_);
        if (!authority_thread() || !matches(exact) || workers_[exact.worker_].phase != Phase::Offered)
            return false;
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
            throw std::invalid_argument("resident heap access supports exactly one or two native workers");
        return width;
    }

    std::optional<FrameAccess> claim_frame(std::size_t index, const FrameTicket& exact) {
        std::lock_guard lock(mutex_);
        if (!worker_thread(index) || index != exact.worker_ || !matches(exact) ||
            workers_[index].phase != Phase::Offered) return std::nullopt;
        workers_[index].phase = Phase::Owned;
        return FrameAccess(*this, index);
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
        if (slot.phase != Phase::Owned || slot.kind != kind) std::terminate();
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
    std::uint64_t serial_ = 0;
    std::size_t heap_depth_ = 0;
    bool closed_ = false, pair_live_ = false;
    std::array<Scalar, max_operands> words_{};
    std::size_t word_count_ = 0;
};

} // namespace neura::nvm
