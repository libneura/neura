#pragma once

#include "server/scoped_lookup_vm.hpp"

namespace neura::server {

// VM owner side of an already authenticated, admitted NWM2 application
// route. Not a launcher, readiness stamp, provider or listener.
class ScopedLookupChildBridge {
    using Key = worker::MuxKey;
    using VM = ScopedLookupVm;
    using Packet = worker::MuxPacket;
public:
    enum class Send { Queued, Backpressure, Invalid, Retired };
    explicit ScopedLookupChildBridge(VM& vm) : vm_(vm) {}
    ScopedLookupChildBridge(const ScopedLookupChildBridge&) = delete;
    ScopedLookupChildBridge& operator=(const ScopedLookupChildBridge&) = delete;
    ~ScopedLookupChildBridge() { if (!closed_) disconnect(); }

    // The supplied key/call number are from the transport owner, not guest
    // fields. A V4 caller must already have authenticated admission and
    // observed its marker ACK before letting pump() publish.
    bool bind(Key key, std::uint32_t call, const VM::Offer& offer) {
        vm_.require_owner();
        if (closed_ || !call || key.slot >= lanes_.size() || !key.generation || !vm_.valid_offer(offer))
            return false;
        auto& lane = lanes_[key.slot];
        if (lane.pending || key.generation <= lane.generation ||
            std::ranges::any_of(lanes_, [&](const auto& l) { return l.pending && l.pending->offer == offer; }))
            return false;
        const auto& k = offer.receipt.request;
        const auto& o = offer.receipt.owner;
        scoped_lookup_wire::Identity id{call, k.slot, k.domain, k.generation, o.task, o.scope, offer.receipt.sequence};
        if (!scoped_lookup_wire::shaped(id) || !scoped_lookup_wire::shaped_key(offer.key)) return false;
        lane.generation = key.generation;
        lane.pending.emplace(Pending{offer, id});
        return true;
    }

    // A failed queue commits no wire call or transport sequence. A queued
    // Call creates a wire tombstone until an exact Return, even after the
    // VM consumes its own canonical cancellation.
    template<class Sink> Send pump(Key key, std::uint64_t sequence, Sink&& queue) {
        vm_.require_owner();
        auto* pending = find(key);
        if (!pending || pending->sent) return Send::Invalid;
        if (!vm_.valid_offer(pending->offer)) {
            discard(key, *pending);
            return Send::Retired;
        }
        const auto encoded = scoped_lookup_wire::encode(scoped_lookup_wire::Call{pending->id, pending->offer.key});
        const auto status = queue(Packet{key, worker::Direction::WorkerToHost, sequence, worker::FrameKind::Call, encoded});
        if (status == worker::MuxResult::Backpressure) return Send::Backpressure;
        if (status != worker::MuxResult::Accepted) return Send::Invalid;
        pending->sent = true;
        return Send::Queued;
    }

    bool cancel(Key key) {
        vm_.require_owner();
        auto* pending = find(key);
        if (!pending) return false;
        if (!pending->sent) discard(key, *pending);
        else (void)vm_.cancel(pending->offer.receipt.request);
        return true;
    }

    VM::Return receive(const Packet& packet) {
        vm_.require_owner();
        auto* pending = find(packet.key);
        if (!pending || !pending->sent) return VM::Return::Stale;
        const auto result = scoped_lookup_wire::decode_reply(packet, packet.key, pending->id);
        if (!result) return VM::Return::Stale;
        const auto outcome = vm_.complete(pending->offer, result->result);
        if (outcome != VM::Return::Stale) lanes_[packet.key.slot].pending.reset();
        return outcome;
    }

    bool outstanding(Key key) {
        vm_.require_owner();
        return find(key) != nullptr;
    }

    bool quiescent() const {
        vm_.require_owner();
        return !closed_ && std::ranges::none_of(lanes_,[](const auto& lane){ return lane.pending.has_value(); });
    }

    // No Return is possible after actual channel loss. Revoke every VM
    // receipt; pending VM Cancel events still go through the VM owner.
    void disconnect() {
        vm_.require_owner();
        if (closed_) return;
        for (std::uint32_t i = 0; i < lanes_.size(); ++i)
            if (auto& lane = lanes_[i]; lane.pending) discard({i,lane.generation}, *lane.pending);
        closed_ = true;
    }

private:
    struct Pending { VM::Offer offer; scoped_lookup_wire::Identity id; bool sent = false; };
    struct Lane { std::uint64_t generation = 0; std::optional<Pending> pending; };
    Pending* find(Key key) {
        if (closed_ || key.slot >= lanes_.size() || lanes_[key.slot].generation != key.generation) return nullptr;
        auto& pending = lanes_[key.slot].pending;
        return pending ? &*pending : nullptr;
    }
    void discard(Key key, const Pending& pending) {
        vm_.abandon_offer(pending.offer);
        lanes_[key.slot].pending.reset();
    }
    VM& vm_;
    std::array<Lane, ScopedLookupProfileV4::lanes> lanes_{};
    bool closed_ = false;
};

} // namespace neura::server
