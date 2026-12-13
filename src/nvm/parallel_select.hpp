#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace neura::nvm::experimental {

// Detached select domain: all channels/timers are private, and plain
// send/receive use a one-arm selection. One transition mutex covers every
// object; no code can bypass it via an independent channel instance.
class ParallelSelect {
public:
    static constexpr std::size_t max_arms = 8;
    enum class Kind { Send, Receive, Timer };
    struct Arm {
        Kind kind;
        std::size_t object;
        std::uint64_t value = 0;
    };
    struct Ticket {
        std::uint64_t domain = 0;
        std::uint64_t sequence = 0;
        bool operator==(const Ticket&) const = default;
    };
    enum class Status { Sent, Value, Timeout, Closed, Default, Cancelled, Pending, Limit, Invalid, Stale, Diverged };
    struct Choice {
        Status status;
        std::size_t arm = 0;
        std::uint64_t value = 0;
        bool operator==(const Choice&) const = default;
    };
    struct Result {
        Choice choice;
        Ticket ticket{};
        Ticket notified{};  // One peer committed in the same transaction, if any.
    };

    ParallelSelect(std::uint64_t domain, std::span<const std::size_t> capacities,
                   std::size_t timer_count, std::size_t wait_limit)
        : domain_(require_domain(domain)), timers_(timer_count), waiters_(wait_limit) {
        channels_.reserve(capacities.size());
        for (auto capacity : capacities) channels_.emplace_back(capacity);
    }

    // expected checks a replay-authorized immediate choice, never forcing
    // readiness or changing the rotation. The caller gates replay before
    // entry; disagreement leaves every registration and object unchanged.
    Result select(std::span<const Arm> arms, std::size_t rotation = 0,
                  bool has_default = false, bool already_cancelled = false,
                  std::optional<Choice> expected = std::nullopt) {
        std::lock_guard guard(mutex_);
        if (arms.empty()) return {{Status::Invalid}};
        if (arms.size() > max_arms) return {{Status::Limit}};
        for (const auto& arm : arms) {
            if (!valid(arm)) return {{Status::Invalid}};
        }
        rotation %= arms.size();
        for (std::size_t offset = 0; offset < arms.size(); ++offset) {
            const auto index = (rotation + offset) % arms.size();
            auto plan = prepare(arms[index], index);
            if (!plan) continue;
            if (expected && *expected != plan->choice) return {{Status::Diverged}};
            return commit(arms[index], *plan);
        }
        if (has_default) {
            Choice choice{Status::Default, arms.size()};
            if (expected && *expected != choice) return {{Status::Diverged}};
            arm_timers(arms);
            return {choice};
        }
        if (already_cancelled) {
            Choice choice{Status::Cancelled, rotation};
            if (expected && *expected != choice) return {{Status::Diverged}};
            return {choice};
        }
        if (expected) return {{Status::Diverged}};
        if (sequence_ == std::numeric_limits<std::uint64_t>::max()) return {{Status::Limit}};
        for (auto& wait : waiters_) {
            if (wait.sequence) continue;
            wait.count = arms.size();
            wait.rotation = rotation;
            for (std::size_t index = 0; index < wait.count; ++index) wait.arms[index] = arms[index];
            arm_timers(arms);
            wait.sequence = ++sequence_;  // Publish all arms together.
            return {{Status::Pending}, ticket(wait)};
        }
        return {{Status::Limit}};
    }

    bool close(std::size_t channel) {
        std::lock_guard guard(mutex_);
        if (channel >= channels_.size() || channels_[channel].closed) return false;
        channels_[channel].closed = true;
        settle(Kind::Send, channel, Status::Closed);
        settle(Kind::Receive, channel, Status::Closed);
        return true;
    }

    // Virtual readiness only: no clock, host access or external effects.
    bool fire(std::size_t timer) {
        std::lock_guard guard(mutex_);
        if (timer >= timers_.size() || !timers_[timer].armed || timers_[timer].fired) return false;
        timers_[timer] = {.armed = false, .fired = true};
        settle(Kind::Timer, timer, Status::Timeout);
        return true;
    }

    bool cancel(Ticket key) {
        std::lock_guard guard(mutex_);
        auto* wait = find(key);
        if (!wait || !pending(*wait)) return false;
        // All supported arm kinds can report cancellation. Join/provider
        // arms are unavailable rather than treated as cancellable.
        complete(*wait, {Status::Cancelled, wait->rotation});
        return true;
    }

    Result take(Ticket key) {
        std::lock_guard guard(mutex_);
        auto* wait = find(key);
        if (!wait) return {{Status::Stale}};
        const auto choice = wait->choice;
        if (choice.status != Status::Pending) *wait = {};
        return {choice};
    }

private:
    struct Channel {
        explicit Channel(std::size_t capacity) : buffer(capacity) {}
        std::vector<std::uint64_t> buffer;
        std::size_t head = 0;
        std::size_t size = 0;
        bool closed = false;

        void push(std::uint64_t value) {
            buffer[(head + size) % buffer.size()] = value;
            ++size;
        }
        void pop() {
            head = (head + 1) % buffer.size();
            --size;
        }
    };
    struct Timer {
        bool armed = false;
        bool fired = false;
    };
    struct Waiter {
        std::array<Arm, max_arms> arms{};
        Choice choice{Status::Pending};
        std::uint64_t sequence = 0;
        std::size_t count = 0;
        std::size_t rotation = 0;
    };
    struct Peer {
        Waiter* wait = nullptr;
        std::size_t index = 0;
    };
    struct Plan {
        Choice choice;
        Peer peer{};
    };

    static std::uint64_t require_domain(std::uint64_t domain) {
        if (domain == 0) throw std::invalid_argument("select domain must have a nonzero incarnation");
        return domain;
    }

    bool valid(const Arm& arm) const {
        switch (arm.kind) {
        case Kind::Send:
        case Kind::Receive: return arm.object < channels_.size();
        case Kind::Timer: return arm.object < timers_.size();
        }
        return false;
    }

    Ticket ticket(const Waiter& wait) const { return {domain_, wait.sequence}; }

    Waiter* find(Ticket key) {
        if (!key.sequence || key.domain != domain_) return nullptr;
        for (auto& wait : waiters_)
            if (wait.sequence == key.sequence) return &wait;
        return nullptr;
    }

    static bool pending(const Waiter& wait) {
        return wait.sequence != 0 && wait.choice.status == Status::Pending;
    }

    Peer first(Kind kind, std::size_t object) {
        Peer first;
        for (auto& wait : waiters_) {
            if (!pending(wait) || (first.wait && first.wait->sequence < wait.sequence)) continue;
            // Duplicate arms are separate registered positions in source
            // order. Rotation governs immediate selection, not FIFO ties.
            for (std::size_t index = 0; index < wait.count; ++index) {
                if (wait.arms[index].kind != kind || wait.arms[index].object != object) continue;
                first = {&wait, index};
                break;
            }
        }
        return first;
    }

    static void complete(Waiter& wait, Choice choice) {
        // One outcome makes all registrations ineligible at once. No
        // per-object list can retain an arm of a completed ticket.
        wait.choice = choice;
        wait.count = 0;
    }

    void settle(Kind kind, std::size_t object, Status status) {
        for (auto peer = first(kind, object); peer.wait; peer = first(kind, object)) {
            complete(*peer.wait, {status, peer.index});
        }
    }

    void arm_timers(std::span<const Arm> arms) {
        for (const auto& arm : arms) {
            if (arm.kind == Kind::Timer && !timers_[arm.object].fired)
                timers_[arm.object].armed = true;
        }
    }

    // Pure readiness/read-from check under the domain lock. In particular
    // a losing send arm cannot buffer a value or wake a peer as a side effect.
    std::optional<Plan> prepare(Arm arm, std::size_t index) {
        if (arm.kind == Kind::Timer)
            return timers_[arm.object].fired ? std::optional<Plan>{{{Status::Timeout, index}}} : std::nullopt;
        const auto& channel = channels_[arm.object];
        if (arm.kind == Kind::Send) {
            if (channel.closed) return Plan{{Status::Closed, index}};
            const auto peer = first(Kind::Receive, arm.object);
            if (peer.wait || channel.size < channel.buffer.size()) return Plan{{Status::Sent, index}, peer};
        } else {
            const auto peer = first(Kind::Send, arm.object);
            if (channel.size) return Plan{{Status::Value, index, channel.buffer[channel.head]}, peer};
            if (peer.wait) return Plan{{Status::Value, index, peer.wait->arms[peer.index].value}, peer};
            if (channel.closed) return Plan{{Status::Closed, index}};
        }
        return std::nullopt;
    }

    Result commit(Arm arm, Plan plan) {
        const auto status = plan.choice.status;
        if (status != Status::Sent && status != Status::Value) return {plan.choice};
        auto& channel = channels_[arm.object];
        const auto peer = plan.peer;
        if (status == Status::Sent) {
            if (peer.wait) complete(*peer.wait, {Status::Value, peer.index, arm.value});
            else channel.push(arm.value);
        } else if (channel.size) {
            channel.pop();
            if (peer.wait) {
                channel.push(peer.wait->arms[peer.index].value);
                complete(*peer.wait, {Status::Sent, peer.index});
            }
        } else {
            complete(*peer.wait, {Status::Sent, peer.index});
        }
        return {plan.choice, {}, peer.wait ? ticket(*peer.wait) : Ticket{}};
    }

    const std::uint64_t domain_;
    std::mutex mutex_;
    std::vector<Channel> channels_;
    std::vector<Timer> timers_;
    std::vector<Waiter> waiters_;
    std::uint64_t sequence_ = 0;
};

} // namespace neura::nvm::experimental
