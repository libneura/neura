#pragma once

#ifdef __linux__

#include "driver.hpp"
#include "reactor_wakeup.hpp"

namespace neura::nvm {

// Experimental single-reactor seam. Publishers may run on other threads;
// every other operation is owned by the reactor. This component neither
// owns executions nor advances their clocks. The embedder must own native
// readiness and timer dispatch and resolve a route's execution before poll().
class HostCompletionBridge {
    struct Identity {};

public:
    class ExecutionId {
    public:
        ExecutionId() = default;
        bool operator==(const ExecutionId& other) const noexcept;

    private:
        friend class HostCompletionBridge;
        ExecutionId(const std::shared_ptr<Identity>& bridge, std::uint64_t generation)
            : bridge_(bridge), generation_(generation) {}
        std::weak_ptr<Identity> bridge_;
        std::uint64_t generation_ = 0;
    };

    class Route {
    public:
        Route() = default;
        const ExecutionId& execution() const noexcept { return execution_; }
        std::uint64_t sequence() const noexcept { return sequence_; }

    private:
        friend class HostCompletionBridge;
        Route(ExecutionId execution, std::uint64_t sequence, ReactorWakeup::Key key,
              std::shared_ptr<ExternalSignal> signal)
            : execution_(std::move(execution)), sequence_(sequence), key_(std::move(key)),
              signal_(std::move(signal)) {}
        ExecutionId execution_;
        std::uint64_t sequence_ = 0;
        ReactorWakeup::Key key_;
        std::shared_ptr<ExternalSignal> signal_;
    };

    class Publisher {
    public:
        ExternalWait wait_source() const { return ExternalWait{signal_}; }
        // Publish the provider's detached result before calling notify().
        // Do not signal wait_source() separately, as that would not wake
        // the reactor. No application callback runs on the producer.
        ReactorWakeup::Publish notify() const;

    private:
        friend class HostCompletionBridge;
        Publisher(ReactorWakeup::Publisher wake, std::shared_ptr<ExternalSignal> signal)
            : wake_(std::move(wake)), signal_(std::move(signal)) {}
        ReactorWakeup::Publisher wake_;
        std::shared_ptr<ExternalSignal> signal_;
    };

    static constexpr std::size_t max_batch = 64;
    explicit HostCompletionBridge(std::uint32_t capacity);
    std::optional<ExecutionId> open_execution();
    bool close_execution(const ExecutionId& execution);
    std::optional<Publisher> subscribe(const ExecutionId& execution, std::uint64_t sequence);
    bool retire(const ExecutionId& execution, std::uint64_t sequence);
    ReactorWakeup::Watch watch() const { return mailbox_.watch(); }
    // Stops admission, invalidates old routes, and wakes the poller.
    void close();
    // At most min(output.size(), max_batch) readiness routes, FIFO by
    // wake publication. This is not a language delivery order. An embedder
    // that groups multiple routes at one reference scheduling point must
    // preserve its readiness snapshot and per-execution sequence order.
    ReactorWakeup::Batch drain(std::span<Route> output);
    // Inspect exactly one matching external phase. The embedder supplies a
    // live queue belonging to the given execution. The caller retires the
    // subscription upon completion, cancellation, or a nonexternal phase.
    std::optional<PendingRequests::Done> poll(const Route& route, const ExecutionId& execution,
                                             PendingRequests& pending);

private:
    bool owns(const ExecutionId& execution) const noexcept;
    using Subscriptions = std::map<std::uint64_t, ReactorWakeup::Key>;
    const std::shared_ptr<Identity> identity_ = std::make_shared<Identity>();
    ReactorWakeup mailbox_;
    const std::size_t capacity_;
    std::uint64_t generation_ = 0;
    bool closed_ = false;
    std::map<std::uint64_t, Subscriptions> executions_;
    std::map<ReactorWakeup::Key, Route> routes_;
};

} // namespace neura::nvm

#endif // __linux__
