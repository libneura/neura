#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace neura::nvm::experimental {

// Single-channel M1/M5 core. Values are detached test scalars, not heap
// handles. No VM objects, waits on worker threads, or callbacks. The caller
// owns the channel lifetime and must provide a unique, nonzero incarnation
// for each instance whose tokens may reach the same completion router.
class ParallelChannel {
public:
    struct Ticket {
        std::uint64_t incarnation = 0;
        std::uint64_t sequence = 0;
        bool operator==(const Ticket&) const = default;
    };

    enum class Status { Sent, Value, Pending, Closed, Cancelled, WouldBlock, WaitLimit, Stale };

    struct Result {
        Status status;
        std::uint64_t value = 0;  // Only valid for Value.
        Ticket ticket{};         // Only valid for a newly registered Pending.
        Ticket notified{};       // Optional peer whose result just committed.
    };

    ParallelChannel(std::uint64_t incarnation, std::size_t capacity, std::size_t waiter_limit)
        : incarnation_(require_incarnation(incarnation)), buffer_(capacity), waiters_(waiter_limit) {}

    Result send(std::uint64_t value, bool may_wait = true, bool already_cancelled = false) {
        std::lock_guard guard(mutex_);
        if (closed_) return {Status::Closed};
        if (auto* receiver = first(Kind::Receive)) {
            // The receiver's value and the sender's success commit together.
            ready(*receiver, Status::Value, value);
            return {Status::Sent, 0, {}, ticket(*receiver)};
        }
        if (size_ < buffer_.size()) {
            push(value);
            return {Status::Sent};
        }
        return suspend(Kind::Send, value, may_wait, already_cancelled);
    }

    Result receive(bool may_wait = true, bool already_cancelled = false) {
        std::lock_guard guard(mutex_);
        if (size_ != 0) {
            const auto value = pop();
            // A new sender cannot take a slot ahead of a registered one.
            if (auto* sender = first(Kind::Send)) {
                push(sender->value);
                ready(*sender, Status::Sent);
                return {Status::Value, value, {}, ticket(*sender)};
            }
            return {Status::Value, value};
        }
        if (auto* sender = first(Kind::Send)) {
            const auto value = sender->value;
            ready(*sender, Status::Sent);
            return {Status::Value, value, {}, ticket(*sender)};
        }
        if (closed_) return {Status::Closed};
        return suspend(Kind::Receive, 0, may_wait, already_cancelled);
    }

    // Sets closed and commits each queued wait in the same transaction.
    // Existing buffered values are untouched. Polling stale keys remains safe;
    // a future scheduler must notify owners of these completions outside locks.
    bool close() {
        std::lock_guard guard(mutex_);
        if (closed_) return false;
        closed_ = true;
        for (auto& wait : waiters_) {
            if (pending(wait)) ready(wait, Status::Closed);
        }
        return true;
    }

    bool cancel(Ticket key) {
        std::lock_guard guard(mutex_);
        auto* wait = find(key);
        if (!wait || !pending(*wait)) return false;
        ready(*wait, Status::Cancelled);
        return true;
    }

    // Taking a completion consumes the ticket; a duplicate or a stale
    // callback cannot consume a newer operation's result after slot reuse.
    Result take(Ticket key) {
        std::lock_guard guard(mutex_);
        auto* wait = find(key);
        if (!wait) return {Status::Stale};
        if (pending(*wait)) return {Status::Pending};
        const Result result{wait->status, wait->value};
        *wait = {};
        return result;
    }

private:
    enum class Kind { Send, Receive };
    struct Waiter {
        std::uint64_t sequence = 0;
        Kind kind = Kind::Send;
        Status status = Status::Pending;
        std::uint64_t value = 0;
    };

    static std::uint64_t require_incarnation(std::uint64_t value) {
        if (value == 0) throw std::invalid_argument("channel incarnation must be nonzero");
        return value;
    }

    static bool pending(const Waiter& wait) {
        return wait.sequence != 0 && wait.status == Status::Pending;
    }

    static void ready(Waiter& wait, Status status, std::uint64_t value = 0) {
        wait.status = status;
        wait.value = value;
    }

    Ticket ticket(const Waiter& wait) const { return {incarnation_, wait.sequence}; }

    Waiter* find(Ticket key) {
        if (key.sequence == 0 || key.incarnation != incarnation_) return nullptr;
        for (auto& wait : waiters_) {
            if (wait.sequence == key.sequence) return &wait;
        }
        return nullptr;
    }

    Waiter* first(Kind kind) {
        Waiter* oldest = nullptr;
        for (auto& wait : waiters_) {
            if (wait.kind == kind && pending(wait) && (!oldest || wait.sequence < oldest->sequence)) {
                oldest = &wait;
            }
        }
        return oldest;
    }

    Result suspend(Kind kind, std::uint64_t value, bool may_wait, bool already_cancelled) {
        if (!may_wait) return {Status::WouldBlock};
        if (already_cancelled) return {Status::Cancelled};
        if (sequence_ == std::numeric_limits<std::uint64_t>::max()) return {Status::WaitLimit};
        for (auto& wait : waiters_) {
            if (wait.sequence != 0) continue;
            wait = {++sequence_, kind, Status::Pending, value};
            return {Status::Pending, 0, ticket(wait)};
        }
        return {Status::WaitLimit};
    }

    void push(std::uint64_t value) {
        buffer_[(head_ + size_) % buffer_.size()] = value;
        ++size_;
    }

    std::uint64_t pop() {
        const auto value = buffer_[head_];
        head_ = (head_ + 1) % buffer_.size();
        --size_;
        return value;
    }

    const std::uint64_t incarnation_;
    std::mutex mutex_;
    std::vector<std::uint64_t> buffer_;
    std::vector<Waiter> waiters_;
    std::uint64_t sequence_ = 0;
    std::size_t head_ = 0;
    std::size_t size_ = 0;
    bool closed_ = false;
};

} // namespace neura::nvm::experimental
