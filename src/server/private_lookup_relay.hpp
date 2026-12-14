#pragma once

#include "server/private_sqlite_lookup.hpp"
#include "server/scoped_lookup_wire.hpp"

namespace neura::server::private_lookup {

// Local authority seam only. The enclosing authenticated transport supplies
// the admitted identity and original deadline; this does not launch a role.
// One relay owns one provider for one process incarnation on one thread.
class Relay {
    using Key = worker::MuxKey;
    using Wire = scoped_lookup_wire::Identity;
    using Result = scoped_lookup_wire::Result;
    using Error = scoped_lookup_wire::Error;
public:
    using Clock = Owner::Clock;
    enum class Intake { Staged, Refused, Invalid };
    enum class Send { Queued, Backpressure, Disconnected };
    enum class Flush { Empty, Pending, Queued, Backpressure, Disconnected };

    explicit Relay(Owner& provider) : provider_(provider) {}
    Relay(const Relay&) = delete;
    Relay& operator=(const Relay&) = delete;
    ~Relay() { if (!closed_) disconnect(); }

    Intake accept(const worker::MuxPacket& packet, const scoped_lookup_wire::Admission& admitted,
                  std::uint64_t authenticated_process, Clock::time_point original_deadline) {
        check_owner();
        if (closed_ || authenticated_process != provider_.generation() || packet.key.slot >= lanes_.size())
            return Intake::Invalid;
        const auto call = scoped_lookup_wire::decode_call(packet, admitted);
        if (!call) return Intake::Invalid;
        auto& lane = lanes_[packet.key.slot];
        if (lane.pending || packet.key.generation <= lane.consumed) return Intake::Invalid;
        const Route route{authenticated_process, packet.key.generation, call->id.task,
                          call->id.scope, call->id.sequence, packet.key.slot};
        const auto submitted = provider_.submit(route, call->key, original_deadline);
        if (submitted == Admission::Invalid || submitted == Admission::Closed) return Intake::Invalid;
        lane.consumed = packet.key.generation;
        lane.pending.emplace(Pending{route, call->id, original_deadline});
        if (submitted == Admission::Accepted) {
            lane.pending->waiting = true;
            return Intake::Staged;
        }
        lane.pending->result = submitted == Admission::Busy ? Error::Busy : Error::Cancelled;
        return Intake::Refused;
    }

    // The caller sends its existing outer Cancel before flushing this terminal
    // Return. The tombstone is kept until transport accepts the Return.
    bool revoke(Key key, Wire exact) {
        check_owner();
        auto* job = find(key);
        if (!job || job->id != exact || job->revoked) return false;
        cancel(*job);
        return true;
    }

    // Only a nonblocking, non-reentering transport owner may be a sink. It
    // must copy/queue the bytes iff it returns Queued. It chooses the existing
    // NWM2 direction/sequence and does not advance sequence on backpressure.
    template<class Sink> Flush flush(Key key, Sink&& send) {
        check_owner();
        auto* job = find(key);
        if (!job) return Flush::Empty;
        if (!job->revoked && Clock::now() >= job->deadline) cancel(*job);
        if (job->waiting) {
            if (auto reply = provider_.take(job->route)) {
                job->waiting = false;
                job->result = decode(*reply);
            }
        }
        // Also arbitrate expiry after harvesting; a previously cached value
        // can never survive a later expired/backpressured attempt.
        if (!job->revoked && Clock::now() >= job->deadline) cancel(*job);
        if (job->waiting) return Flush::Pending;
        auto bytes = scoped_lookup_wire::encode(scoped_lookup_wire::Reply{job->id, job->result});
        switch (send(key, std::span<const std::uint8_t>(bytes))) {
        case Send::Queued: lanes_[key.slot].pending.reset(); return Flush::Queued;
        case Send::Backpressure: return Flush::Backpressure;
        case Send::Disconnected: disconnect(); return Flush::Disconnected;
        }
        throw std::logic_error("invalid private lookup transport status");
    }

    // Dead channel only: there is no receiver for outstanding Return. A
    // still-live cancelled lane instead needs revoke() and terminal flush().
    // The embedding must retain the provider and its drain ownership until
    // physical_debt() is false (or joins the detached executor).
    void disconnect() {
        check_owner();
        if (closed_) return;
        closed_ = true;
        for (auto& lane : lanes_) {
            if (lane.pending && lane.pending->waiting) (void)provider_.cancel(lane.pending->route);
            lane.pending.reset();
        }
        provider_.close();
    }
    nvm::ReactorWakeup::Watch physical_watch() const {
        check_owner();
        return provider_.physical_watch();
    }
    std::optional<Route> take_physical_ready() {
        check_owner();
        return provider_.take_physical_ready();
    }
    bool physical_debt() {
        check_owner();
        return provider_.physical_debt();
    }

private:
    struct Pending {
        Route route;
        Wire id;
        Clock::time_point deadline;
        Result result{Error::Rejected};
        bool waiting = false, revoked = false;
    };
    struct Lane { std::uint64_t consumed = 0; std::optional<Pending> pending; };

    void check_owner() const {
        if (thread_ != std::this_thread::get_id())
            throw std::logic_error("private lookup relay used off owner");
    }
    Pending* find(Key key) {
        if (closed_ || key.slot >= lanes_.size()) return nullptr;
        auto& lane = lanes_[key.slot];
        return lane.pending && lane.consumed == key.generation ? &*lane.pending : nullptr;
    }
    void cancel(Pending& job) {
        if (job.waiting) (void)provider_.cancel(job.route);
        job.waiting = false;
        job.revoked = true;
        job.result = Error::Cancelled;
    }
    static Result decode(const nvm::HostCompletion& reply) {
        if (reply.exit_status || !reply.value.bytes.empty() || !reply.value.elements.empty()) return Error::Rejected;
        if (reply.success) return std::bit_cast<std::int64_t>(reply.value.bits);
        return reply.value.bits == static_cast<std::uint64_t>(Miss::NotFound) ? Error::NotFound : Error::Rejected;
    }

    const std::thread::id thread_ = std::this_thread::get_id();
    Owner& provider_;
    std::array<Lane, 2> lanes_{};
    bool closed_ = false;
};

} // namespace neura::server::private_lookup
