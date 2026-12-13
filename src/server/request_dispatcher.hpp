#pragma once

#include "nvm/resource_budget.hpp"

#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace neura::server {

// Experimental dispatch of independent reference executions, NOT an OS
// isolation boundary. The caller owns the workers and reactor. Providers
// may retain tickets but never pointers into the request: an invalidated
// wait can still complete physically. Quiesce workers before destruction.
template <class Context>
class RequestDispatcher {
    struct Identity {
        std::size_t slot;
    };

public:
    // A new identity for every admission. Outstanding notifications keep
    // only that identity alive, never the execution or its budget.
    using Id = std::shared_ptr<const Identity>;
    struct Ticket {
        Id id;
        std::uint64_t turn;
    };
    enum class Step { Yield, Park, Finish };

    RequestDispatcher(std::size_t capacity, nvm::ResourceBudget budget)
        : budget_(std::move(budget)), slots_(capacity), queue_(capacity) {
        if (!capacity) throw std::invalid_argument("a request dispatcher needs capacity");
        free_.reserve(capacity);
        for (std::size_t i = capacity; i > 0; --i) free_.push_back(i - 1);
    }

    // The FIFO place stays charged while parked or running: transitioning
    // back to runnable must never fail for lack of space. On refusal the
    // caller keeps its context. Execution memory has its own separate cost.
    [[nodiscard]] Id admit(std::unique_ptr<Context>& context) {
        if (!context) throw std::invalid_argument("missing request context");
        nvm::ResourceAmounts charge{};
        charge[static_cast<std::size_t>(nvm::RetainedResource::QueuedWork)] = 1;
        auto lease = budget_.try_reserve(charge);
        if (!lease) return {};
        auto id = std::make_shared<Identity>();
        std::lock_guard lock(mutex_);
        if (draining_ || free_.empty()) return {};
        id->slot = free_.back();
        if (!lease->commit()) throw std::logic_error("lost dispatch reservation");
        free_.pop_back();
        auto& slot = slots_[id->slot];
        slot.lease = std::move(lease);
        slot.id = id;
        slot.context = std::move(context);
        enqueue(slot);
        return id;
    }

    void drain() {
        std::lock_guard lock(mutex_);
        draining_ = true;
    }

    // A false run_one result only means there is no *ready* work.
    // Parked, owned and retiring requests still count until teardown.
    std::size_t active() {
        std::lock_guard lock(mutex_);
        return slots_.size() - free_.size();
    }

    // Observe an exact admission's committed wait without acquiring
    // the VM or granting permission to resume it.
    bool parked(const Id& id) {
        std::lock_guard lock(mutex_);
        const auto* slot = find(id);
        return slot && slot->state == State::Parked;
    }

    // A ticket is a one-shot readiness hint for a *turn*, not a provider
    // answer. The owner rechecks its own pending requests on resumption.
    bool notify(const Ticket& ticket) {
        std::lock_guard lock(mutex_);
        auto* slot = find(ticket.id);
        if (!slot || slot->turn != ticket.turn || slot->notified || slot->state == State::Ready) return false;
        wake(*slot);
        return true;
    }

    // Logical cancellation only. The owner observes it on its next slice
    // and performs any required provider cleanup before returning Finish.
    bool cancel(const Id& id) {
        std::lock_guard lock(mutex_);
        auto* slot = find(id);
        if (!slot || slot->cancelled) return false;
        slot->cancelled = true;
        if (slot->state != State::Ready) wake(*slot);
        return true;
    }

    // Invoke one bounded, nonblocking slice without holding the dispatcher
    // mutex. Arm waits with this turn's ticket before returning Park. A
    // racing notification is latched until the owner relinquishes the VM.
    template <class Slice>
    bool run_one(Slice&& slice) {
        std::unique_lock lock(mutex_);
        if (!count_) return false;
        auto& slot = slots_[queue_[head_]];
        if (slot.turn == std::numeric_limits<std::uint64_t>::max())
            throw std::overflow_error("request dispatch ticket exhausted");
        head_ = (head_ + 1) % queue_.size();
        --count_;
        slot.state = State::Running;
        slot.notified = false;
        const Ticket ticket{slot.id, ++slot.turn};
        const bool cancelled = slot.cancelled;
        lock.unlock();

        Step step;
        try {
            step = slice(*slot.context, ticket, cancelled);
        } catch (...) {
            retire(slot);
            throw;
        }
        if (step == Step::Finish) {
            retire(slot);
        } else {
            lock.lock();
            if (step == Step::Park && !slot.notified) slot.state = State::Parked;
            else enqueue(slot);
        }
        return true;
    }

private:
    enum class State { Empty, Ready, Running, Parked };
    struct Slot {
        Id id;
        std::optional<nvm::ResourceBudget::Lease> lease;
        std::unique_ptr<Context> context;
        State state = State::Empty;
        std::uint64_t turn = 0;
        bool cancelled = false;
        bool notified = false;
    };

    // Call with mutex_ held. A different dispatcher's identity never
    // compares equal, even if its slot and turn numbers match.
    Slot* find(const Id& id) {
        if (!id || id->slot >= slots_.size()) return nullptr;
        auto& slot = slots_[id->slot];
        return slot.id == id ? &slot : nullptr;
    }

    void enqueue(Slot& slot) {
        slot.state = State::Ready;
        queue_[(head_ + count_) % queue_.size()] = slot.id->slot;
        ++count_;
    }

    void wake(Slot& slot) {
        if (slot.state == State::Running) slot.notified = true;
        else enqueue(slot);
    }

    void retire(Slot& slot) {
        std::unique_lock lock(mutex_);
        const auto index = slot.id->slot;
        slot.id.reset(); // reject late notifications before teardown
        lock.unlock();
        slot.context.reset();
        slot.lease.reset();
        lock.lock();
        slot = Slot{};
        free_.push_back(index);
    }

    nvm::ResourceBudget budget_;
    std::mutex mutex_;
    std::vector<Slot> slots_;
    std::vector<std::size_t> queue_;
    std::vector<std::size_t> free_;
    std::size_t head_ = 0;
    std::size_t count_ = 0;
    bool draining_ = false;
};

} // namespace neura::server
