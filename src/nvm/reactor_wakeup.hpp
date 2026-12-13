#pragma once

#ifdef __linux__

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>

namespace neura::nvm {

// Explicit Linux readiness mailbox: one eventfd for many external producers.
// The reactor alone registers/retires keys and routes drained notifications.
// A producer only holds a Publisher, never a callback or VM reference.
// The mailbox and its watches are not safe to use across fork.
class ReactorWakeup {
    struct State;

public:
    class Key {
    public:
        // Indexing hint only; compare the complete generation and run key
        // before routing an event from a per-mailbox slot table.
        std::uint32_t slot_hint() const noexcept { return slot_; }
        Key() = default;
        bool operator==(const Key& other) const noexcept;
        bool operator<(const Key& other) const noexcept;

    private:
        friend class ReactorWakeup;
        Key(const std::shared_ptr<State>& run, std::uint32_t slot, std::uint64_t generation)
            : run_(run), slot_(slot), generation_(generation) {}
        std::weak_ptr<State> run_;
        std::uint32_t slot_ = 0;
        std::uint64_t generation_ = 0;
    };

    enum class Publish { Queued, Coalesced, Retired, Closed };
    class Publisher {
    public:
        Publish notify() const;
        const Key& key() const noexcept { return key_; }

    private:
        friend class ReactorWakeup;
        explicit Publisher(Key key) : key_(std::move(key)) {}
        Key key_;
    };

    class Watch {
    public:
        // Borrowed fd for a level-triggered poll/epoll registration. Never
        // close or read it directly. The Watch pins its lifetime across a
        // concurrent owner close until the reactor unregisters it.
        int descriptor() const noexcept;
    private:
        friend class ReactorWakeup;
        explicit Watch(std::shared_ptr<State> run) : run_(std::move(run)) {}
        std::shared_ptr<State> run_;
    };

    struct Batch {
        std::size_t count = 0;
        bool closed = false;
    };

    static constexpr std::uint32_t maximum_capacity = 1'048'576;

    // One slot per registered operation. No allocations at publication, no
    // per-operation descriptors, and no scan proportional to slot capacity.
    explicit ReactorWakeup(std::uint32_t capacity);
    ~ReactorWakeup();
    ReactorWakeup(const ReactorWakeup&) = delete;
    ReactorWakeup& operator=(const ReactorWakeup&) = delete;

    std::optional<Publisher> subscribe();
    bool retire(const Key& key);
    // Single reactor, FIFO by first publication. A key can be notified
    // again after a drain, until retired. Drain at most output.size() and
    // leave residual notifications readable. Route the detached batch
    // before reusing its operation slots, or validate each key via active().
    Batch drain(std::span<Key> output);
    bool active(const Key& key) const;
    Watch watch() const { return Watch(run_); }

    // Wake an idle reactor, discard queued notifications and prevent future
    // publication. May run concurrently; callers must join reactor work
    // before destroying the mailbox itself. A retained Watch remains valid.
    void close();

private:
    std::shared_ptr<State> run_;
};

} // namespace neura::nvm

#endif // __linux__
