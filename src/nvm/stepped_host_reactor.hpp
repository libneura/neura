#pragma once

#ifdef __linux__
#include "driver.hpp"
#include "reactor_wakeup.hpp"

#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace neura::nvm {

// Experimental Linux stepped driver. Not an alternate reference scheduler.
// The embedder serializes each scope and delivers the returned answers at
// a legal scheduling point before advancing it. Only opted-in stable
// descriptor leases, external signals and explicit steady-clock timers are
// supported; borrowed/dynamic watches and provider background work are not. The
// embedder owns scope teardown and VM scheduling, and cannot mix ordinary
// PendingRequests::poll/wait with attached watches. Construct after the
// last fork. Only Wake may be used by producer threads.
class SteppedHostReactor {
public:
    class Scope {
    public:
        std::int64_t now() { return clock_.now(); }
        PendingRequests& pending() { return pending_; }
        std::uint64_t id() const { return id_; }
    private:
        friend class SteppedHostReactor;
        explicit Scope(std::uint64_t id) : id_(id), pending_(clock_) { pending_.use_stepped_wait_owner(); }
        const std::uint64_t id_;
        SteadyTaskClock clock_;
        PendingRequests pending_;
        std::set<std::uint64_t> registrations_;
        std::optional<std::int64_t> scheduler_timer_;
    };

    class Wake {
    public:
        ReactorWakeup::Publish notify() const;
    private:
        friend class SteppedHostReactor;
        Wake(ReactorWakeup::Publisher publisher, std::shared_ptr<ExternalSignal> signal)
            : publisher_(std::move(publisher)), signal_(std::move(signal)) {}
        ReactorWakeup::Publisher publisher_;
        std::shared_ptr<ExternalSignal> signal_;
    };

    struct Attached { std::uint64_t generation; std::optional<Wake> wake; };
    struct Answer { std::uint64_t scope; PendingRequests::Done done; };
    struct Turn {
        std::vector<Answer> answers;
        // (scope, sequence) that changed wait sources without settling.
        std::vector<std::pair<std::uint64_t, std::uint64_t>> reattach;
        std::vector<std::uint64_t> scheduler_timers;
        std::int64_t now = 0;
    };
    explicit SteppedHostReactor(std::uint32_t capacity);
    ~SteppedHostReactor();
    SteppedHostReactor(const SteppedHostReactor&) = delete;
    SteppedHostReactor& operator=(const SteppedHostReactor&) = delete;
    std::shared_ptr<Scope> open_scope();
    void close_scope(const Scope& scope);
    // Return no watch for unsupported sources, full admission, foreign
    // scopes, stale IDs, or a descriptor already registered. The reactor
    // holds a native lease and one private epoll descriptor duplicate until
    // retirement. Producers must notify only
    // through the returned Wake, once the operation is attached.
    std::optional<Attached> attach(const Scope& scope, std::uint64_t sequence);
    void retire(std::uint64_t generation);
    void cancel(std::uint64_t generation);
    void set_scheduler_timer(const Scope& scope, std::optional<std::int64_t> deadline);
    // Snapshots observed readiness and due deadlines before provider calls.
    // Snapshotted operations are attempted in (scope, request sequence)
    // order. At most capacity operations and capacity timers per turn.
    Turn poll_turn(int timeout_ms = 0);

private:
    struct State;
    std::unique_ptr<State> state_;
    void retire_active(std::uint64_t generation);
};

} // namespace neura::nvm
#endif
