#pragma once

#include "nvm/scalar_cell_port.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>

namespace neura::nvm {

// Bounded ownership/undo contract for two independent numeric arenas. This
// is not a FrameStack adapter, scheduler, GC permission, or replay policy.
class ScalarWriteLease {
public:
    static constexpr std::size_t capacity = 128;
    struct Cell {
        std::uint64_t bits = 0; // Preserve even dormant bits on rollback.
        unsigned width = 0;    // Zero: opaque/unaddressable by this contract.
        bool initialized = false;
        bool operator==(const Cell&) const = default;
    };
    using Snapshot = std::array<Cell, capacity>;

    class Frame {
        friend class ScalarWriteLease;
    public:
        explicit Frame(std::span<const Cell> cells) {
            if (cells.size() > capacity) throw std::invalid_argument("scalar frame capacity");
            for (const auto& value : cells)
                if (value.width > 64 || (!value.width && (value.initialized || value.bits)) ||
                    (value.initialized && !fits(value.width, value.bits)))
                    throw std::invalid_argument("invalid scalar frame cell");
            std::ranges::copy(cells, cells_.begin());
        }
        ~Frame() { if (armed_) std::terminate(); } // Bound storage must outlive settlement.
        Frame(const Frame&) = delete;
        Frame& operator=(const Frame&) = delete;
        std::optional<Snapshot> snapshot() const noexcept {
            if (authority_ != std::this_thread::get_id() || armed_) return {};
            return cells_;
        }
        std::optional<std::uint64_t> revision() const noexcept {
            if (authority_ != std::this_thread::get_id() || armed_) return {};
            return revision_;
        }
    private:
        const std::thread::id authority_ = std::this_thread::get_id();
        Snapshot cells_{};
        std::uint64_t revision_ = 1;
        bool armed_ = false; // Only the authority ever reads/writes this.
    };

    class Ticket {
        friend class ScalarWriteLease;
        Ticket(std::uint64_t run, std::uint64_t epoch, unsigned lane, std::uint64_t revision)
            : run_(run), epoch_(epoch), lane_(lane), revision_(revision) {}
    public:
        bool operator==(const Ticket&) const = default;
    private:
        std::uint64_t run_, epoch_;
        unsigned lane_;
        std::uint64_t revision_;
    };

    class Grant {
        friend class ScalarWriteLease;
        explicit Grant(std::array<Ticket, 2> tickets) : tickets_(tickets) {}
    public:
        const Ticket& at(std::size_t lane) const { return tickets_.at(lane); }
    private:
        std::array<Ticket, 2> tickets_;
    };

    enum class Decision { Commit, Rollback };
    enum class Settlement { Refused, Committed, RolledBack };

    class Writer {
        friend class ScalarWriteLease;
        Writer(ScalarWriteLease& owner, Ticket ticket) noexcept
            : owner_(&owner), ticket_(ticket), native_(std::this_thread::get_id()) {}
    public:
        Writer(Writer&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)), ticket_(other.ticket_), native_(other.native_) {}
        Writer(const Writer&) = delete;
        Writer& operator=(const Writer&) = delete;
        ~Writer() { finish(false); }

        std::optional<std::uint64_t> cell(std::size_t slot) const noexcept {
            if (!mine() || slot >= capacity) return {};
            const auto& value = owner_->lanes_[ticket_.lane_].frame->cells_[slot];
            if (!value.width || !value.initialized) return {};
            return value.bits;
        }

        bool apply(std::span<const ScalarCellWrite> writes) noexcept {
            if (!mine()) return false;
            auto& lane = owner_->lanes_[ticket_.lane_];
            auto& cells = lane.frame->cells_;
            return lane.undo.apply(writes, [&](auto i) { return cells[i].width; },
                [&](auto i) { return Word{cells[i].bits, static_cast<std::uint8_t>(cells[i].initialized)}; },
                [&](auto i, Word w) { cells[i].bits = w.bits; cells[i].initialized = w.initialized != 0; });
        }

        void finish(bool success) noexcept {
            if (!owner_) return;
            if (!mine()) std::terminate();
            auto* owner = std::exchange(owner_, nullptr);
            owner->return_owner(ticket_, success);
        }
    private:
        bool mine() const noexcept { return owner_ && native_ == std::this_thread::get_id(); }
        ScalarWriteLease* owner_;
        Ticket ticket_;
        std::thread::id native_;
    };

    ScalarWriteLease() = default;
    ~ScalarWriteLease() { if (armed_) std::terminate(); } // Quiesce and explicitly settle before destruction.
    ScalarWriteLease(const ScalarWriteLease&) = delete;
    ScalarWriteLease& operator=(const ScalarWriteLease&) = delete;

    std::optional<Grant> arm(Frame& left, std::uint64_t left_revision, Frame& right, std::uint64_t right_revision,
                             std::array<std::size_t, 2> limits) {
        std::lock_guard lock(mutex_);
        if (!authority() || !run_ || armed_ || epoch_ == UINT64_MAX || &left == &right ||
            left.authority_ != authority_ || right.authority_ != authority_ || left.armed_ || right.armed_ ||
            left.revision_ != left_revision || right.revision_ != right_revision ||
            left_revision == UINT64_MAX || right_revision == UINT64_MAX ||
            limits[0] > capacity || limits[1] > capacity) return {};
        ++epoch_;
        const std::array frames{&left, &right};
        for (unsigned lane = 0; lane < 2; ++lane) {
            lanes_[lane].frame = frames[lane];
            lanes_[lane].undo = Undo(limits[lane]);
            lanes_[lane].phase = Phase::Offered;
            frames[lane]->armed_ = true;
        }
        armed_ = true;
        return Grant({Ticket{run_, epoch_, 0, left_revision}, Ticket{run_, epoch_, 1, right_revision}});
    }

    std::optional<Writer> claim(Ticket ticket) {
        std::lock_guard lock(mutex_);
        const auto caller = std::this_thread::get_id();
        if (authority() || !matches(ticket) || aborted_ || lanes_[ticket.lane_].phase != Phase::Offered ||
            lanes_[1U - ticket.lane_].native == caller) return {};
        auto& lane = lanes_[ticket.lane_];
        lane.native = caller;
        lane.phase = Phase::Running;
        return Writer(*this, ticket);
    }

    bool abandon(const Grant& grant) noexcept {
        std::lock_guard lock(mutex_);
        if (!authority() || !matches(grant) || aborted_) return false;
        aborted_ = true;
        for (auto& lane : lanes_)
            if (lane.phase == Phase::Offered) lane.phase = Phase::Returned;
        return true; // Running owners must still acknowledge their return.
    }

    Settlement settle(const Grant& grant, Decision decision) noexcept {
        std::lock_guard lock(mutex_);
        if (!authority() || !matches(grant) ||
            std::ranges::any_of(lanes_, [](const auto& lane) { return lane.phase != Phase::Returned; }))
            return Settlement::Refused;
        if (decision == Decision::Commit && (aborted_ ||
            std::ranges::any_of(lanes_, [](const auto& lane) { return !lane.success || lane.undo.failed(); })))
            return Settlement::Refused;
        for (auto& lane : lanes_) {
            if (decision == Decision::Rollback) {
                lane.undo.rollback([&](auto i, Word w) {
                    lane.frame->cells_[i].bits = w.bits;
                    lane.frame->cells_[i].initialized = w.initialized != 0;
                });
            } else ++lane.frame->revision_;
            lane.frame->armed_ = false;
            lane = {};
        }
        armed_ = aborted_ = false;
        return decision == Decision::Commit ? Settlement::Committed : Settlement::RolledBack;
    }

private:
    using Undo = ScalarCellUndo<capacity>;
    using Word = Undo::Word;
    enum class Phase : std::uint8_t { Empty, Offered, Running, Returned };
    struct Lane {
        Frame* frame = nullptr;
        std::thread::id native;
        Undo undo{0};
        Phase phase = Phase::Empty;
        bool success = false;
    };
    static bool fits(unsigned width, std::uint64_t bits) noexcept { return Undo::fits(width, bits); }
    static std::uint64_t new_run() noexcept {
        auto value = next_run_.load(std::memory_order_relaxed);
        while (value != UINT64_MAX)
            if (next_run_.compare_exchange_weak(value, value + 1, std::memory_order_relaxed)) return value;
        return 0;
    }
    bool authority() const noexcept { return authority_ == std::this_thread::get_id(); }
    bool matches(Ticket t) const noexcept {
        return armed_ && t.run_ == run_ && t.epoch_ == epoch_ && t.lane_ < 2 &&
            lanes_[t.lane_].frame->revision_ == t.revision_;
    }
    bool matches(const Grant& grant) const noexcept { return matches(grant.at(0)) && matches(grant.at(1)); }

    void return_owner(Ticket ticket, bool success) noexcept {
        std::lock_guard lock(mutex_);
        if (!matches(ticket)) std::terminate();
        auto& lane = lanes_[ticket.lane_];
        if (lane.phase != Phase::Running || lane.native != std::this_thread::get_id()) std::terminate();
        lane.success = success;
        lane.phase = Phase::Returned;
    }

    inline static std::atomic<std::uint64_t> next_run_{1};
    const std::thread::id authority_ = std::this_thread::get_id();
    const std::uint64_t run_ = new_run();
    std::mutex mutex_;
    std::array<Lane, 2> lanes_{};
    std::uint64_t epoch_ = 0;
    bool armed_ = false, aborted_ = false;
};

} // namespace neura::nvm
