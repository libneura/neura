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
#include <thread>
#include <utility>

namespace neura::nvm {

// One authority and one enrolled resident for one run. A real frame loan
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
        Ticket(std::uint64_t run, std::uint64_t serial, Source source) noexcept
            : run_(run), serial_(serial), source_(source) {}
        std::uint64_t run_, serial_;
        Source source_;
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
        FrameAccess(FrameAccess&& other) noexcept : owner_(std::exchange(other.owner_, nullptr)) {}
        FrameAccess& operator=(FrameAccess&&) = delete;
        ~FrameAccess() { if (owner_) owner_->return_worker(Kind::Frame); }

    private:
        friend class ResidentHeapAccess;
        explicit FrameAccess(ResidentHeapAccess& owner) noexcept : owner_(&owner) {}
        ResidentHeapAccess* owner_;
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
        ~DetachedWork() { if (owner_) owner_->return_worker(Kind::Detached); }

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
        Enrollment(Enrollment&& other) noexcept : owner_(std::exchange(other.owner_, nullptr)) {}
        Enrollment& operator=(Enrollment&&) = delete;
        ~Enrollment() { if (owner_) owner_->retire_worker(); }

        std::optional<FrameAccess> claim(const FrameTicket& exact) {
            return owner_ ? owner_->claim_frame(exact) : std::nullopt;
        }
        std::optional<DetachedWork> claim(const DetachedTicket& exact) {
            return owner_ ? owner_->claim_detached(exact) : std::nullopt;
        }

    private:
        friend class ResidentHeapAccess;
        explicit Enrollment(ResidentHeapAccess& owner) noexcept : owner_(&owner) {}
        ResidentHeapAccess* owner_;
    };

    ResidentHeapAccess() noexcept : run_(reserve_run()), authority_(std::this_thread::get_id()) {}
    ResidentHeapAccess(const ResidentHeapAccess&) = delete;
    ResidentHeapAccess& operator=(const ResidentHeapAccess&) = delete;

    // Called once by the real worker during its private startup handshake.
    // Binding never gives the worker heap authority.
    std::optional<Enrollment> enroll_worker() {
        std::lock_guard lock(mutex_);
        const auto caller = std::this_thread::get_id();
        if (closed_ || !run_ || caller == authority_ || ever_enrolled_ ||
            phase_ != Phase::Idle || heap_depth_) return std::nullopt;
        worker_ = caller;
        ever_enrolled_ = true;
        return Enrollment(*this);
    }

    // Authoritative allocation/resource commit and its nested collection
    // can each hold one guard. No borrow can be offered during this tenure.
    std::optional<HeapAccess> try_heap() {
        std::lock_guard lock(mutex_);
        if (!authority_thread() || closed_ || (phase_ != Phase::Idle && kind_ == Kind::Frame) ||
            heap_depth_ == std::numeric_limits<std::size_t>::max()) return std::nullopt;
        ++heap_depth_;
        return HeapAccess(*this);
    }

    std::optional<FrameTicket> offer_frame(Source source) {
        std::lock_guard lock(mutex_);
        if (heap_depth_ || !offerable(source)) return std::nullopt;
        publish(Kind::Frame, source);
        return FrameTicket(run_, serial_, source_);
    }

    // Caller must have physically restored the original frame first.
    bool retire_frame(const FrameTicket& exact) { return settle(exact, Phase::Returned); }
    // Order matters even if submission races cancellation: forbid an
    // unclaimed worker first, then restore the frame and retire the loan.
    bool revoke_offered_frame(const FrameTicket& exact) {
        std::lock_guard lock(mutex_);
        if (!authority_thread() || phase_ != Phase::Offered || !matches(exact)) return false;
        phase_ = Phase::Returned;
        return true;
    }

    // Authority supplies type and initialization provenance from the loaded
    // image; no reference, float lane or composite word can enter the slot.
    // The canonical turn keeps the actual frame and logical claim. The
    // speculative worker may only compute from the sealed scalar copy.
    std::optional<DetachedTicket> offer_detached(std::uint64_t authority_task, Source source,
                                                  std::span<const Scalar> operands) {
        if (!authority_thread() || !source.task || source.task == authority_task || operands.size() > max_operands)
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
        if (!offerable(source)) return std::nullopt;
        publish(Kind::Detached, source);
        words_ = normalized;
        word_count_ = operands.size();
        return DetachedTicket(run_, serial_, source_);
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
        return worker_ == std::thread::id{} && !heap_depth_ && phase_ == Phase::Idle;
    }

    bool close() {
        std::lock_guard lock(mutex_);
        if (!authority_thread() || closed_ || heap_depth_ || phase_ != Phase::Idle) return false;
        closed_ = true;
        return true;
    }

private:
    std::optional<FrameAccess> claim_frame(const FrameTicket& exact) {
        std::lock_guard lock(mutex_);
        if (!worker_thread() || phase_ != Phase::Offered || !matches(exact)) return std::nullopt;
        phase_ = Phase::Owned;
        return FrameAccess(*this);
    }

    std::optional<DetachedWork> claim_detached(const DetachedTicket& exact) {
        std::lock_guard lock(mutex_);
        if (!worker_thread() || phase_ != Phase::Offered || !matches(exact)) return std::nullopt;
        phase_ = Phase::Owned;
        return DetachedWork(*this, words_, word_count_);
    }

    void retire_worker() noexcept {
        std::lock_guard lock(mutex_);
        if (!worker_thread() || phase_ == Phase::Owned) std::terminate();
        worker_ = {};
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
    bool worker_thread() const noexcept { return std::this_thread::get_id() == worker_; }

    bool offerable(Source source) const noexcept {
        return authority_thread() && !closed_ && worker_ != std::thread::id{} && phase_ == Phase::Idle &&
               serial_ != std::numeric_limits<std::uint64_t>::max() &&
               source.queue_generation && source.frame_epoch &&
               source.function != nvr::absent && source.block != nvr::absent;
    }

    void publish(Kind kind, Source source) noexcept {
        ++serial_;
        kind_ = kind;
        source_ = source;
        phase_ = Phase::Offered;
    }

    template<Kind kind>
    bool matches(const Ticket<kind>& exact) const noexcept {
        return exact.run_ == run_ && exact.serial_ == serial_ && exact.source_ == source_ && kind_ == kind;
    }

    template<Kind kind>
    bool settle(const Ticket<kind>& exact, Phase needed) {
        std::lock_guard lock(mutex_);
        if (!authority_thread() || phase_ != needed || !matches(exact)) return false;
        phase_ = Phase::Idle;
        word_count_ = 0;
        return true;
    }

    void return_worker(Kind kind) noexcept {
        std::lock_guard lock(mutex_);
        if (!worker_thread() || phase_ != Phase::Owned || kind_ != kind) std::terminate();
        phase_ = Phase::Returned;
    }

    void end_heap() noexcept {
        std::lock_guard lock(mutex_);
        if (!authority_thread() || !heap_depth_) std::terminate();
        --heap_depth_;
    }

    inline static std::atomic<std::uint64_t> next_run_{1};
    const std::uint64_t run_;
    const std::thread::id authority_;
    std::mutex mutex_;
    std::thread::id worker_;
    std::uint64_t serial_ = 0;
    Source source_{};
    Kind kind_ = Kind::Frame;
    Phase phase_ = Phase::Idle;
    std::size_t heap_depth_ = 0;
    bool closed_ = false;
    bool ever_enrolled_ = false;
    std::array<Scalar, max_operands> words_{};
    std::size_t word_count_ = 0;
};

} // namespace neura::nvm
