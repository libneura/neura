#pragma once

#ifdef __linux__
#include "server/private_lookup_relay.hpp"
#include "server/reviewed_scoped_lookup_wire.hpp"

namespace neura::server {

// One reviewed prepared process's host-only lookup leg. The embedding has
// already authenticated the process/role and observed the exact NWM2 Call in
// Routes. It still owns transport lifetime, app admission, the response
// writer and the eventual Done/retire; none of those are a SQLite result.
class ReviewedLookupHostLeg final {
public:
    using Clock=private_lookup::Owner::Clock;
    using Key=worker::MuxKey;
    using Packet=worker::MuxPacket;
    using Identity=scoped_lookup_wire::Identity;
    using Intake=private_lookup::Relay::Intake;
    enum class Pump { Idle, Pending, Backpressure, CancellationPending, CancelQueued, ReturnQueued, Invalid };

    ReviewedLookupHostLeg(reviewed_lookup_wire::Routes& routes,std::uint64_t authenticated_incarnation,
                          std::string approved_catalog,std::string_view approved_pin)
        : routes_(routes),provider_(authenticated_incarnation,std::move(approved_catalog),approved_pin),relay_(provider_) {}
    ReviewedLookupHostLeg(const ReviewedLookupHostLeg&)=delete;
    ReviewedLookupHostLeg& operator=(const ReviewedLookupHostLeg&)=delete;

    Intake accept(const Packet& packet) {
        check_owner();
        if (closed_ || invalid_ || packet.key.slot>=lanes_.size() || lanes_[packet.key.slot]) return Intake::Invalid;
        const auto owner=routes_.lookup_custody(packet.key);
        if (!owner || owner->stopped) return Intake::Invalid;
        const auto authority=admission(*owner);
        const auto parsed=scoped_lookup_wire::decode_call(packet,authority);
        if (!parsed || parsed->id!=owner->identity || parsed->key!=owner->lookup_key) return Intake::Invalid;
        const auto result=relay_.accept(packet,authority,provider_.generation(),owner->deadline);
        if (result!=Intake::Invalid) lanes_[packet.key.slot]=Pending{*owner};
        return result;
    }

    // Only the still-owned Lookup wait may be cancelled here. After its
    // productive Return entered the wire queue, this leg refuses instead of
    // guessing what the child/writer has since published. The embedding must
    // separately support that crossing before using this leg on a listener.
    bool request_cancel(Key key,Identity exact) {
        check_owner();
        auto* pending=find(key);
        if (!pending || pending->owner.identity!=exact || pending->phase!=Phase::Lookup ||
            !matches(*pending,false)) return false;
        return arm_cancel(*pending);
    }

    // The sink must be the embedding's nonblocking, non-reentrant NWM2
    // queue. The caller's existing total outbound sequence advances only on
    // actual queue acceptance, including the Cancel before its typed Return.
    template<class Queue>
    Pump pump(Key key,std::uint64_t& sequence,Queue&& queue) {
        check_owner();
        if (closed_ || invalid_) return Pump::Invalid;
        auto* pending=find(key);
        if (!pending) return Pump::Idle;
        if (sequence==UINT64_MAX || !matches(*pending,pending->phase==Phase::CancelQueued)) return invalidate();
        if (pending->phase==Phase::Lookup && Clock::now()>=pending->owner.deadline)
            if (!arm_cancel(*pending)) return invalidate();

        auto send=[&](worker::FrameKind kind,std::span<const std::uint8_t> body,Clock::time_point now) {
            auto result=worker::MuxResult::Protocol;
            const auto committed=routes_.enqueue({key,worker::Direction::HostToWorker,sequence,kind,body},now,
                [&](const Packet& packet) {
                    result=queue(packet);
                    return result==worker::MuxResult::Accepted;
                });
            if (committed) ++sequence;
            return result;
        };
        if (pending->phase==Phase::NeedCancel) {
            const auto result=send(worker::FrameKind::Cancel,{},Clock::now());
            if (result==worker::MuxResult::Backpressure) return Pump::Backpressure;
            if (result!=worker::MuxResult::Accepted) return invalidate();
            pending->phase=Phase::CancelQueued;
            return Pump::CancelQueued;
        }

        bool expired_before_queue=false,revoked_inside_flush=false,bad_queue=false;
        const auto flushed=relay_.flush(key,[&](Key exact,std::span<const std::uint8_t> encoded) {
            using namespace scoped_lookup_wire;
            const auto reply=decode_reply({exact,worker::Direction::HostToWorker,sequence,worker::FrameKind::Return,encoded},
                                          key,pending->owner.identity);
            if (!reply) {bad_queue=true; return private_lookup::Relay::Send::Backpressure;}
            const auto cancelled=reply->result==Result{Error::Cancelled};
            if (pending->phase==Phase::Lookup && cancelled) {
                // Relay may discover expiry after our first clock read.
                // Its logical tombstone exists, but the wire still needs Cancel.
                revoked_inside_flush=true;
                return private_lookup::Relay::Send::Backpressure;
            }
            if (cancelled!=(pending->phase==Phase::CancelQueued)) {
                bad_queue=true;
                return private_lookup::Relay::Send::Backpressure;
            }
            const auto now=Clock::now();
            if (!cancelled && now>=pending->owner.deadline) {
                expired_before_queue=true;
                return private_lookup::Relay::Send::Backpressure;
            }
            const auto result=send(worker::FrameKind::Return,encoded,now);
            if (result==worker::MuxResult::Accepted) return private_lookup::Relay::Send::Queued;
            bad_queue=result!=worker::MuxResult::Backpressure;
            return private_lookup::Relay::Send::Backpressure;
        });
        if (bad_queue) return invalidate();
        if (revoked_inside_flush) {
            pending->phase=Phase::NeedCancel;
            return Pump::CancellationPending;
        }
        if (expired_before_queue)
            return arm_cancel(*pending) ? Pump::CancellationPending : invalidate();
        switch (flushed) {
        case private_lookup::Relay::Flush::Pending: return Pump::Pending;
        case private_lookup::Relay::Flush::Backpressure: return Pump::Backpressure;
        case private_lookup::Relay::Flush::Queued:
            lanes_[key.slot].reset();
            return Pump::ReturnQueued;
        default: return invalidate();
        }
    }

    void disconnect() {
        check_owner();
        if (closed_) return;
        closed_=true;
        relay_.disconnect();
        for (auto& lane:lanes_) lane.reset();
        // Do not close the watch or pretend a late physical job stopped.
    }

    nvm::ReactorWakeup::Watch physical_watch() const { return relay_.physical_watch(); }
    std::optional<private_lookup::Route> take_physical_ready() { return relay_.take_physical_ready(); }
    bool physical_debt() { return relay_.physical_debt(); }

private:
    friend class PreparedReviewedLookupRelay;
    using OwnerFactory=private_lookup::Owner (*)(std::uint64_t,std::string,std::string_view);

    // This private constructor is reachable only through the exact
    // prepared relay and its compiled native fixture friend.
    ReviewedLookupHostLeg(reviewed_lookup_wire::Routes& routes,std::uint64_t authenticated_incarnation,
                          std::string approved_catalog,std::string_view approved_pin,OwnerFactory open,
                          private_lookup::Owner::PhysicalBudget capacity={})
        : routes_(routes),provider_(open(authenticated_incarnation,std::move(approved_catalog),approved_pin)),
          relay_(provider_) {
        if (capacity) provider_.bind_physical_budget(std::move(capacity));
    }
    using Custody=reviewed_lookup_wire::Routes::LookupCustody;
    enum class Phase { Lookup, NeedCancel, CancelQueued };
    struct Pending { Custody owner; Phase phase=Phase::Lookup; };

    void check_owner() const {
        if (owner_!=std::this_thread::get_id()) throw std::logic_error("reviewed lookup leg used off reactor");
    }
    Pending* find(Key key) {
        if (closed_ || invalid_ || key.slot>=lanes_.size()) return nullptr;
        auto& slot=lanes_[key.slot];
        return slot && slot->owner.outer==key ? &*slot : nullptr;
    }
    static scoped_lookup_wire::Admission admission(const Custody& owner) {
        const auto& id=owner.admitted;
        return {owner.outer,owner.identity.call,id.slot,id.domain,id.generation,id.task,id.scope,id.sequence};
    }
    bool matches(const Pending& pending,bool stopped) const {
        auto expected=pending.owner;
        expected.stopped=stopped;
        return routes_.lookup_custody(expected.outer)==expected;
    }
    bool arm_cancel(Pending& pending) {
        if (!relay_.revoke(pending.owner.outer,pending.owner.identity)) return false;
        pending.phase=Phase::NeedCancel;
        return true;
    }
    Pump invalidate() { invalid_=true; return Pump::Invalid; }

    const std::thread::id owner_=std::this_thread::get_id();
    reviewed_lookup_wire::Routes& routes_;
    private_lookup::Owner provider_;
    private_lookup::Relay relay_;
    std::array<std::optional<Pending>,scoped_stream_wire::lanes> lanes_{};
    bool invalid_=false,closed_=false;
};

} // namespace neura::server
#endif
