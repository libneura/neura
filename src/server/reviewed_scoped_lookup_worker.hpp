#pragma once

#ifdef __linux__
#include "server/bodyless_app_exchange.hpp"
#include "server/reviewed_scoped_lookup_app.hpp"
#include "server/reviewed_scoped_lookup_wire.hpp"

namespace neura::server {

// One confined worker's semantic controller. The embedding authenticates the
// process/role/channel, verifies each Assign anchor, owns the WorkerMuxSocket
// and drives these bounded turns. There is no launcher, HTTP owner, catalog,
// provider, credential or filesystem capability on this side of the wire.
class ReviewedScopedLookupWorker final {
public:
    using App=ReviewedScopedLookupApp;
    using Clock=App::Clock;
    using Key=worker::MuxKey;
    using Packet=worker::MuxPacket;
    using Frame=worker::FrameKind;
    using Direction=worker::Direction;
    using Result=worker::MuxResult;
    using Writer=ScopedStreamLease;
    using Routes=reviewed_lookup_wire::Routes;
    enum class Pump { Idle, Queued, Failed };

    explicit ReviewedScopedLookupWorker(std::shared_ptr<const nvr::Image> image,
                                        reviewed_lookup_wire::Mode mode=reviewed_lookup_wire::Mode::Historical)
        : app_(std::move(image),reviewed_lookup_wire::uses_permit(mode) ?
               App::PermitMode::Controlled : App::PermitMode::Immediate,
               reviewed_lookup_wire::uses_escrow(mode) ?
                   std::optional{App::InitialEscrow{ScopedStreamProfileV2::request_steps+3072,1024}} : std::nullopt),
          routes_(mode),mode_(mode) {}

    bool prepare_until(Clock::time_point cutoff) {
        if (ready_ || failed_) return false;
        ready_=app_.prepare_until(cutoff);
        return ready_ || fail();
    }

    // Call once after committing the separately authenticated Assign and
    // converting its single-use anchor. The worker sees only an approved
    // bounded POST target/body, never a guest-selected host or provider.
    bool assigned(Key key,const nvm::ServerRequest& request,Clock::time_point original_due,std::uint64_t nonce=0) {
        if (!ready_ || failed_ || key.slot>=lanes_.size() || request.target.size()>256 ||
            !std::ranges::all_of(request.target,[](unsigned char c){return c>=0x21 && c<=0x7e && c!='#';}))
            return fail();
        const auto bytes=BodylessAppExchange::bounded_ingress_size(request);
        auto& lane=lanes_[key.slot];
        if (lane.key || !bytes) return fail();
        // Complete bounded allocations before committing the typed lane.
        std::string target=request.target,reassembly;
        reassembly.reserve(*bytes);
        if (!routes_.begin(key,original_due,*bytes,Clock::now(),nonce)) return fail();
        lane.anchor_nonce=nonce;
        lane.target=std::move(target);
        lane.body=std::move(reassembly);
        lane.key=key;
        lane.expected=*bytes;
        lane.due=original_due;
        return true;
    }

    // An already parsed authenticated host frame. Failed/unsupported input
    // poisons this worker, never fails over to an identity-less handler.
    bool input(const Packet& packet) {
        if (!ready_ || failed_ || packet.direction!=Direction::HostToWorker) return fail();
        auto* lane=find(packet.key);
        if (!lane) return fail();
        const auto view=routes_.snapshot(packet.key);
        const bool abort_ingress=packet.kind==Frame::Cancel && view && !view->input_closed &&
            mode_==reviewed_lookup_wire::Mode::PreReceiveAbort &&
            !lane->admitted && !lane->owner && !lane->stopping;
        if (packet.kind==Frame::Cancel && !abort_ingress &&
            (!lane->lookup || !lane->lookup_sent || lane->write || lane->finish || lane->stopping))
            return fail(); // Nothing after BodyEnd except exact existing Lookup cancellation.
        if (!routes_.observe(packet,Clock::now())) return fail();
        switch (packet.kind) {
        case Frame::BodyChunk:
            lane->body.append(reinterpret_cast<const char*>(packet.body.data()),packet.body.size());
            return true;
        case Frame::BodyEnd: {
            if (lane->ingress_abort) return true; // Settles ingress only; never wakes a canonical App Receive.
            if (lane->admitted || lane->stopping || lane->body.size()!=lane->expected) return fail();
            lane->admitted=app_.enqueue_stream(lane->target,lane->due,std::move(lane->body));
            if (!lane->admitted || !lane->admitted->writer->claim_writer()) return fail();
            return true;
        }
        case Frame::Cancel:
            if (abort_ingress) {
                lane->ingress_abort=lane->stopping=true;
                std::string{}.swap(lane->body);
                std::string{}.swap(lane->target);
                return true;
            }
            if (!app_.bridge().cancel(packet.key)) return fail();
            lane->stopping=true;
            return true;
        case Frame::Return:
            return accept_return(*lane,packet);
        default: return fail();
        }
    }

    // One canonical VM slice. No effect here polls a real provider. Calls
    // become wire operations only in pump(), under the exact admitted lane.
    bool step() {
        if (!ready_ || failed_) return false;
        (void)app_.assign_next();
        for (auto& lane:lanes_)
            if (lane.admitted && !lane.owner) lane.owner=app_.last_assignment(lane.admitted->key);
        const auto event=app_.advance();
        if (!event) return true;
        using Kind=nvm::Event::Kind;
        if (event->timer || event->kind==Kind::Completed || event->kind==Kind::Trapped) return fail();
        if (event->kind==Kind::Poll || event->kind==Kind::Waiting || app_.is(*event,App::Op::Receive)) return true;
        if (event->kind==Kind::Cancel) {
            for (auto& lane:lanes_)
                if (lane.stopping && lane.cancel_sequence==event->sequence && !lane.vm_cancelled) {
                    lane.vm_cancelled=lane.permit_abort && lane.parked ?
                        app_.consume_parked_permit_cancel(*lane.parked) : app_.consume_cancel();
                    return lane.vm_cancelled || fail();
                }
            return fail();
        }
        const auto origin=std::ranges::find_if(lanes_,[&](const auto& lane) {
            return lane.owner && lane.owner->owner.task==event->task && !lane.stopping;
        });
        if (origin==lanes_.end()) return fail();
        if (app_.is(*event,App::Op::Permit)) {
            if (!reviewed_lookup_wire::uses_permit(mode_)) return app_.permit() || fail();
            if (origin->parked || origin->permitted) return fail();
            origin->parked=app_.park_current_permit(origin->owner->request);
            return (origin->parked && origin->parked->deadline==origin->due) || fail();
        }
        if (reviewed_lookup_wire::uses_permit(mode_) && !origin->permitted) return fail();
        if (app_.is(*event,App::Op::Lookup)) {
            if (origin->lookup || origin->lookup_sent) return fail();
            const auto offer=app_.stage_lookup();
            if (!offer || offer->receipt.request!=origin->owner->request ||
                offer->receipt.owner!=origin->owner->owner || offer->deadline!=origin->due)
                return fail();
            origin->lookup=*offer;
            origin->cancel_sequence=offer->receipt.sequence;
            return true;
        }
        return app_.offer_stream() || fail();
    }

    // One fair bounded output turn; a backed-up sink leaves both row state
    // and sequence unchanged. The supplied sink queues but never writes
    // guest code or re-enters this controller.
    template<class Queue>
    Pump pump(Queue&& queue) {
        if (!ready_ || failed_) return Pump::Failed;
        for (std::size_t i=0;i<lanes_.size();++i) {
            const auto index=(cursor_+i)%lanes_.size();
            auto& lane=lanes_[index];
            if (!lane.key) continue;
            const auto result=next(lane,queue);
            if (result==Pump::Queued) cursor_=(index+1)%lanes_.size();
            if (result!=Pump::Idle) return result;
        }
        return Pump::Idle;
    }

    template<class RetireWire>
    bool retire(Key key,RetireWire&& retire_wire) {
        auto* lane=find(key);
        if (failed_ || !lane || !lane->terminal || !routes_.retire(key,std::forward<RetireWire>(retire_wire))) return false;
        *lane=Lane{};
        return true;
    }

    bool idle_credit_boundary() {
        return ready_ && !failed_ && reviewed_lookup_wire::uses_credit_control(mode_) &&
            std::ranges::none_of(lanes_,[](const auto& lane){return lane.key.has_value();}) &&
            app_.idle_escrow_boundary();
    }

    std::optional<nvm::Execution::ScopedAppCredit> renew_idle_credit(std::uint64_t control,std::uint64_t credit) {
        if (!ready_ || failed_ || !reviewed_lookup_wire::uses_credit_control(mode_) ||
            std::ranges::any_of(lanes_,[](const auto& lane){return lane.key.has_value();})) return {};
        return app_.renew_idle_escrow(control,credit);
    }

    App::Drain drain_idle_until(Clock::time_point cutoff) {
        if (!ready_ || failed_) return App::Drain::Invalid;
        if (std::ranges::any_of(lanes_,[](const auto& lane){return lane.key.has_value();})) return App::Drain::Busy;
        if (Clock::now()>=cutoff) return App::Drain::Expired;
        const auto result=app_.drain_idle_until(cutoff);
        if (result==App::Drain::Completed) ready_=false;
        else failed_=true;
        return result;
    }
    bool failed() const { return failed_; }

private:
    struct Write {
        Writer::Offer offer;
        scoped_stream_wire::Message message;
        bool framed=false, called=false;
    };
    struct Lane {
        std::optional<Key> key;
        std::optional<ScopedAppStreams::Admission> admitted;
        std::optional<App::R::Receipt> owner;
        std::optional<App::ParkedPermit> parked;
        std::optional<App::VM::CapacityRefusal> capacity;
        bool capacity_sent=false,capacity_acked=false;
        std::optional<reviewed_lookup_wire::PermitMessage> permit_marker;
        std::optional<App::VM::Offer> lookup;
        std::optional<Write> write;
        std::string target,body;
        Clock::time_point due{};
        std::size_t expected=0;
        std::uint64_t sequence=0,cancel_sequence=0,anchor_nonce=0;
        bool permit_abort=false,permit_settled=false,permit_ack=false;
        bool marked=false,permitted=false,lookup_bound=false,lookup_sent=false,finish=false;
        bool stopping=false,vm_cancelled=false,cancel_returned=false,ingress_abort=false;
        bool app_retired=false,reported_head=false,reported_end=false,terminal=false;
    };

    bool fail() { failed_=true; return false; }
    Pump bad() { fail(); return Pump::Failed; }
    Lane* find(Key key) {
        if (key.slot>=lanes_.size()) return nullptr;
        auto& lane=lanes_[key.slot];
        return lane.key==key ? &lane : nullptr;
    }

    bool accept_return(Lane& lane,const Packet& packet) {
        namespace wire=reviewed_lookup_wire;
        if (wire::credit::decode_credit(packet.body)) return true; // Ledger checked the exact echo.
        if (lane.capacity_sent) {
            const auto ack=wire::decode_capacity(packet.body);
            if (!ack || ack->kind!=wire::CapacityKind::Ack || !lane.capacity || lane.capacity_acked ||
                !app_.settle_admission_refusal(*lane.capacity)) return fail();
            lane.capacity_acked=true;
            return true;
        }
        if (!lane.permitted && wire::uses_permit(mode_)) {
            const auto message=wire::decode_permit(packet.body);
            if (!message || !lane.marked || !lane.parked || !lane.permit_marker) return fail();
            using Kind=wire::PermitKind; // Shared ledger already matched the full identity.
            if (!lane.permit_abort && message->kind==Kind::Grant) {
                if (!app_.grant_parked_permit(*lane.parked)) return fail();
                lane.permitted=true;
                lane.parked.reset();
                return true;
            }
            if (!lane.permit_abort && message->kind==Kind::Abort) {
                if (lane.write || lane.lookup || !app_.abort_parked_permit(*lane.parked)) return fail();
                lane.stopping=lane.permit_abort=true;
                lane.cancel_sequence=lane.parked->permit.sequence;
                return true;
            }
            if (lane.permit_abort && lane.permit_settled && !lane.permit_ack && message->kind==Kind::Ack) {
                lane.permit_ack=true;
                return true;
            }
            return fail();
        }
        if (!lane.permitted) {
            if (!lane.marked || !wire::admission(packet.body)) return fail();
            lane.permitted=true;
            return true;
        }
        if (lane.lookup_sent && lane.lookup) {
            const auto result=app_.bridge().receive(packet);
            if (result!=(lane.stopping ? App::VM::Return::Retired : App::VM::Return::Delivered)) return fail();
            lane.lookup.reset();
            lane.cancel_returned=lane.stopping;
            return true;
        }
        const auto ack=wire::stream::decode_bounded(packet.body,wire::call_limit);
        if (!lane.write || !lane.write->called || !ack || *ack!=lane.write->message ||
            !lane.admitted->writer->complete(ack->receipt,ack->success)) return fail();
        lane.finish=ack->receipt.kind==Writer::Kind::Finish;
        lane.write.reset();
        return true;
    }

    template<class Queue>
    Result send(Lane& lane,const Packet& packet,Queue& queue) {
        Result status=Result::Protocol;
        if (routes_.enqueue(packet,Clock::now(),[&](const Packet& p) {
                status=queue(p);
                return status==Result::Accepted;
            })) ++lane.sequence;
        return status;
    }

    template<class Queue>
    Pump next(Lane& lane,Queue& queue) {
        namespace wire=reviewed_lookup_wire;
        const auto snapshot=routes_.snapshot(*lane.key);
        if (!snapshot || snapshot->done) return snapshot ? Pump::Idle : bad();
        const auto call=snapshot->last_call+1;
        auto emit=[&](Frame kind,std::span<const std::uint8_t> bytes={}) {
            const auto result=send(lane,{*lane.key,Direction::WorkerToHost,lane.sequence,kind,bytes},queue);
            return result==Result::Accepted ? Pump::Queued : result==Result::Backpressure ? Pump::Idle : bad();
        };
        auto mark=[&](bool& flag,Frame kind,std::span<const std::uint8_t> bytes={}) {
            const auto result=emit(kind,bytes);
            if (result==Pump::Queued) flag=true;
            return result;
        };
        if (lane.ingress_abort) {
            if (!lane.reported_head) return mark(lane.reported_head,Frame::Head,worker::encode_head({499,{},0}));
            if (!snapshot->input_closed || snapshot->waiting) return Pump::Idle;
            if (!lane.reported_end) return mark(lane.reported_end,Frame::BodyEnd);
            return mark(lane.terminal,Frame::Done);
        }
        if (!snapshot->input_closed) {
            if (snapshot->waiting || snapshot->body_bytes==lane.expected) return Pump::Idle;
            const auto credit=wire::credit::CreditWindow::next(snapshot->last_call,snapshot->body_bytes,lane.expected);
            return credit ? emit(Frame::Call,wire::credit::encode_credit(*credit)) : bad();
        }
        if (wire::uses_escrow(mode_) && !lane.owner) {
            if (lane.admitted && !lane.capacity) lane.capacity=app_.admission_refusal(lane.admitted->key);
            if (lane.capacity) {
                if (Clock::now()>=lane.due) return bad();
                if (!lane.capacity_sent) {
                    const auto& receipt=lane.capacity->attempted_receive;
                    if (lane.marked || lane.parked || lane.lookup || lane.write || lane.capacity->original_deadline!=lane.due)
                        return bad();
                    const wire::CapacityMessage denied{wire::CapacityKind::Refused,
                        {call,receipt.request.slot,receipt.request.domain,receipt.request.generation,
                         receipt.owner.task,receipt.owner.scope,receipt.sequence},lane.anchor_nonce,*lane.key};
                    return mark(lane.capacity_sent,Frame::Call,wire::encode_capacity(denied));
                }
                if (!lane.capacity_acked) return Pump::Idle;
                // Required NWM2 structural closure, not writer output.
                if (!lane.reported_head) return mark(lane.reported_head,Frame::Head,
                                                    worker::encode_head({wire::abort_envelope_status,{},0}));
                if (!lane.reported_end) return mark(lane.reported_end,Frame::BodyEnd);
                return mark(lane.terminal,Frame::Done);
            }
        }
        if (!lane.owner) return Pump::Idle;
        if (!lane.marked && wire::uses_permit(mode_)) {
            if (!lane.parked) return Pump::Idle;
            if (Clock::now()>=lane.due) return bad();
            const auto& p=*lane.parked;
            const auto& r=p.permit;
            const wire::PermitMessage marker{wire::PermitKind::Marker,
                {call,r.request.slot,r.request.domain,r.request.generation,r.owner.task,r.owner.scope,r.sequence},
                call,lane.anchor_nonce,p.receive.sequence,*lane.key};
            const auto result=mark(lane.marked,Frame::Call,wire::encode_permit(marker));
            if (result==Pump::Queued) lane.permit_marker=marker;
            return result;
        }
        if (!lane.marked) {
            const auto& r=*lane.owner;
            return mark(lane.marked,Frame::Call,wire::encode_admission(
                {call,r.request.slot,r.request.domain,r.request.generation,r.owner.task,r.owner.scope,r.sequence}));
        }
        if (lane.permit_abort) {
            if (Clock::now()>=lane.due) return bad();
            if (!lane.vm_cancelled) return Pump::Idle;
            if (!lane.app_retired) {
                if (!lane.parked || !app_.take_aborted_permit(*lane.parked)) return Pump::Idle;
                lane.app_retired=true;
            }
            if (!lane.permit_settled) return mark(lane.permit_settled,Frame::Call,
                wire::encode_permit(wire::permit_as(*lane.permit_marker,wire::PermitKind::Settled,call)));
            if (!lane.permit_ack) return Pump::Idle;
            // Structural envelope required by generic NWM2, never authority.
            if (!lane.reported_head) return mark(lane.reported_head,Frame::Head,
                                                worker::encode_head({wire::abort_envelope_status,{},0}));
            if (!lane.reported_end) return mark(lane.reported_end,Frame::BodyEnd);
            return mark(lane.terminal,Frame::Done);
        }
        if (!lane.permitted) return Pump::Idle;
        if (lane.stopping) {
            if (!lane.cancel_returned || !lane.vm_cancelled) return Pump::Idle;
            if (!lane.app_retired) {
                const auto retired=app_.take_stream(lane.admitted->key);
                if (!retired) return Pump::Idle;
                if (*retired!=Writer::Terminal::AbortedBeforePublication) return bad();
                lane.app_retired=true;
            }
            if (!lane.reported_head) return mark(lane.reported_head,Frame::Head,worker::encode_head({503,{},0}));
            if (!lane.reported_end) return mark(lane.reported_end,Frame::BodyEnd);
            return mark(lane.terminal,Frame::Done);
        }
        if (lane.lookup) {
            if (lane.lookup_sent) return Pump::Idle;
            if (!lane.lookup_bound) {
                if (!app_.bridge().bind(*lane.key,call,*lane.lookup)) return bad();
                lane.lookup_bound=true;
            }
            using Sent=ScopedLookupChildBridge::Send;
            const auto result=app_.bridge().pump(*lane.key,lane.sequence,[&](const Packet& p) { return send(lane,p,queue); });
            if (result==Sent::Queued) { lane.lookup_sent=true; return Pump::Queued; }
            return result==Sent::Backpressure ? Pump::Idle : bad();
        }
        if (lane.finish) {
            if (!lane.app_retired) {
                const auto retired=app_.take_stream(lane.admitted->key);
                if (!retired) return Pump::Idle;
                if (*retired!=Writer::Terminal::Complete) return bad();
                lane.app_retired=true;
            }
            return mark(lane.terminal,Frame::Done);
        }
        if (!lane.write) {
            auto offer=lane.admitted->writer->take();
            if (!offer) return Pump::Idle;
            const auto receipt=offer->receipt;
            if (receipt.request!=lane.owner->request || receipt.scope!=lane.owner->owner ||
                !lane.admitted->writer->authorize(receipt)) return bad();
            lane.write.emplace(Write{std::move(*offer),{call,receipt,true}});
        }
        auto& w=*lane.write;
        if (!w.framed) {
            switch (w.offer.receipt.kind) {
            case Writer::Kind::Open:
                return mark(w.framed,Frame::Head,worker::encode_head(
                    {200,{{"Content-Type",std::string(wire::stream::media)}},-1}));
            case Writer::Kind::Chunk:
                return mark(w.framed,Frame::BodyChunk,{reinterpret_cast<const std::uint8_t*>(w.offer.bytes.data()),
                                                      w.offer.bytes.size()});
            case Writer::Kind::Finish:
                return mark(w.framed,Frame::BodyEnd);
            }
        }
        if (!w.called) return mark(w.called,Frame::Call,wire::stream::encode(w.message));
        return Pump::Idle;
    }

    App app_;
    Routes routes_;
    const reviewed_lookup_wire::Mode mode_;
    std::array<Lane,scoped_stream_wire::lanes> lanes_{};
    std::size_t cursor_=0;
    bool ready_=false,failed_=false;
};

} // namespace neura::server
#endif
