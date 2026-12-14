#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>

namespace neura::nvm {

// Physical command ownership only. An exact receipt never grants a task
// selection, a canonical credit, an effect, or access to a managed heap.
template<class Command, class Result, class Runner, std::size_t Width>
class OwnedTurnMailboxes {
    static_assert(Width && Width <= 8);
    static_assert(std::is_nothrow_move_constructible_v<Command>);
    static_assert(std::is_nothrow_move_constructible_v<Result>);
    static_assert(std::is_nothrow_invocable_r_v<Result, const Runner&, std::size_t, Command>);

public:
    struct Source {
        std::uint64_t task, incarnation, continuation;
        bool operator==(const Source&) const = default;
    };

    class Ticket {
        friend class OwnedTurnMailboxes;
        Ticket(std::uint64_t run, std::size_t lane, std::uint64_t serial, Source source) noexcept
            : run_(run), lane_(lane), serial_(serial), source_(source) {}
    public:
        Source source() const noexcept { return source_; }
        bool operator==(const Ticket&) const = default;
    private:
        std::uint64_t run_;
        std::size_t lane_;
        std::uint64_t serial_;
        Source source_;
    };

    struct Receipt {
        Ticket ticket;
        std::optional<Result> result; // absent: close/cancel won, nothing to retire
    };

    explicit OwnedTurnMailboxes(Runner runner) : runner_(std::move(runner)), run_(new_run()) {}
    ~OwnedTurnMailboxes() { close(); }
    OwnedTurnMailboxes(const OwnedTurnMailboxes&) = delete;
    OwnedTurnMailboxes& operator=(const OwnedTurnMailboxes&) = delete;

    // A failed partial start stays closed; no command can enter before
    // every resident enrolls. start_limit is an internal failure probe.
    bool start(std::size_t start_limit = Width) { return start_width(Width, start_limit); }

    bool start_width(std::size_t width, std::size_t start_limit = Width) {
        std::unique_lock lock(mutex_);
        if (!authority() || !run_ || started_ || closing_ || !width || width > Width) return false;
        started_ = true;
        active_workers_ = width;
        std::size_t count = 0;
        try {
            for (; count < width && count < start_limit; ++count) {
                lanes_[count].worker = std::jthread([this, count] { resident(count); });
                ++starts_;
            }
        } catch (...) {
            lock.unlock();
            close();
            return false;
        }
        if (count != width) {
            lock.unlock();
            close();
            return false;
        }
        enrolled_.wait(lock, [&] { return closing_ || ready_workers_ == active_workers_; });
        return !closing_;
    }

    std::optional<Ticket> try_submit(std::size_t lane, Source source, Command command) {
        std::lock_guard lock(mutex_);
        if (!authority() || closing_ || ready_workers_ != active_workers_ || lane >= active_workers_ ||
            !source.incarnation || !source.continuation) return {};
        auto& slot = lanes_[lane];
        if (slot.phase != Phase::Empty || slot.serial == UINT64_MAX) return {};
        // A newly forged continuation stamp must not double-book the
        // same logical task, even if the other slot has returned already.
        for (const auto& other : lanes_)
            if (other.ticket && other.ticket->source().task == source.task) return {};
        const Ticket ticket{run_, lane, ++slot.serial, source};
        slot.ticket = ticket;
        slot.command.emplace(std::move(command));
        slot.phase = Phase::Submitted;
        slot.changed.notify_one();
        return ticket;
    }

    std::optional<Receipt> try_take(Ticket ticket) {
        std::lock_guard lock(mutex_);
        if (!authority() || !matches(ticket)) return {};
        auto& slot = lanes_[ticket.lane_];
        if (slot.phase != Phase::Returned) return {};
        return take(slot);
    }

    std::optional<Receipt> wait_take(Ticket ticket) {
        std::unique_lock lock(mutex_);
        if (!authority() || !matches(ticket)) return {};
        auto& slot = lanes_[ticket.lane_];
        slot.changed.wait(lock, [&] { return !matches(ticket) || slot.phase == Phase::Returned; });
        if (!matches(ticket)) return {};
        return take(slot);
    }

    bool cancel(Ticket ticket) {
        std::lock_guard lock(mutex_);
        return authority() && matches(ticket) && cancel_slot(lanes_[ticket.lane_]);
    }

    // May be called by a different control thread. A running bounded job
    // acknowledges close by returning; a submitted job need not run.
    // Already returned receipts retain their outcomes and may be taken.
    void close_admission() noexcept {
        std::lock_guard lock(mutex_);
        closing_ = true;
        enrolled_.notify_all();
        for (auto& slot : lanes_) {
            cancel_slot(slot);
            slot.changed.notify_all();
        }
    }

    void close() noexcept {
        std::call_once(close_once_, [&] {
            close_admission();
            for (auto& slot : lanes_) if (slot.worker.joinable()) {
                slot.worker.join();
                ++joins_;
            }
        });
    }

    std::size_t starts() const noexcept { return starts_.load(std::memory_order_relaxed); }
    std::size_t joins() const noexcept { return joins_.load(std::memory_order_relaxed); }

private:
    enum class Phase : std::uint8_t { Empty, Submitted, Running, Returned };
    struct Lane {
        std::condition_variable changed;
        std::jthread worker;
        std::optional<Ticket> ticket;
        std::optional<Command> command;
        std::optional<Result> result;
        std::uint64_t serial = 0;
        Phase phase = Phase::Empty;
        bool cancelled = false;
    };

    static std::uint64_t new_run() noexcept {
        auto candidate = next_run_.load(std::memory_order_relaxed);
        while (candidate != UINT64_MAX)
            if (next_run_.compare_exchange_weak(candidate, candidate + 1, std::memory_order_relaxed))
                return candidate;
        return 0;
    }

    bool authority() const noexcept { return owner_ == std::this_thread::get_id(); }
    bool matches(Ticket ticket) const noexcept {
        return ticket.run_ == run_ && ticket.lane_ < Width && lanes_[ticket.lane_].ticket == ticket;
    }

    static bool cancel_slot(Lane& slot) noexcept {
        if (slot.cancelled || (slot.phase != Phase::Submitted && slot.phase != Phase::Running)) return false;
        slot.cancelled = true;
        if (slot.phase == Phase::Submitted) {
            slot.command.reset();
            slot.phase = Phase::Returned;
            slot.changed.notify_all();
        }
        return true;
    }

    static Receipt take(Lane& slot) noexcept {
        Receipt result{*slot.ticket, std::move(slot.result)};
        slot.result.reset();
        slot.ticket.reset();
        slot.cancelled = false;
        slot.phase = Phase::Empty;
        return result;
    }

    void resident(std::size_t index) noexcept {
        auto& slot = lanes_[index];
        std::unique_lock lock(mutex_);
        ++ready_workers_;
        enrolled_.notify_one();
        for (;;) {
            slot.changed.wait(lock, [&] { return closing_ || slot.phase == Phase::Submitted; });
            if (closing_) return;
            const auto ticket = *slot.ticket;
            auto command = std::move(*slot.command);
            slot.command.reset();
            slot.phase = Phase::Running;
            lock.unlock();
            auto result = runner_(index, std::move(command));
            lock.lock();
            if (!matches(ticket) || slot.phase != Phase::Running) std::terminate();
            if (!slot.cancelled) slot.result.emplace(std::move(result));
            slot.phase = Phase::Returned;
            slot.changed.notify_all();
        }
    }

    inline static std::atomic<std::uint64_t> next_run_{1};
    const Runner runner_;
    const std::uint64_t run_;
    const std::thread::id owner_ = std::this_thread::get_id();
    std::mutex mutex_;
    std::condition_variable enrolled_;
    std::array<Lane, Width> lanes_;
    std::once_flag close_once_;
    std::size_t active_workers_ = 0, ready_workers_ = 0;
    std::atomic<std::size_t> starts_{0}, joins_{0};
    bool started_ = false, closing_ = false;
};

} // namespace neura::nvm
