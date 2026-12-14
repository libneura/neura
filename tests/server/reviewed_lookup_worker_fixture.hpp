#pragma once

#include "server/reviewed_scoped_lookup_worker.hpp"
#include "lookup_prepared_fixture.hpp"

namespace neura::server::lookup_prepared_fixture {

// Real compiled SDK App on the reusable worker controller with a typed peer
// over actual bounded in-memory NWM2 queues. The peer supplies a checked
// signed value; this case starts no SQLite job, process, listener or writer.
inline void reviewed_worker_transport(std::shared_ptr<const nvr::Image> image,bool cancel_lookup) {
    using Child=ReviewedScopedLookupWorker;
    namespace wire=reviewed_lookup_wire;
    using namespace worker;
    using L=ScopedStreamLease;
    using D=Direction;
    using F=FrameKind;
    using K=MuxKey;
    using namespace std::chrono_literals;
    const auto due=Child::Clock::now()+1800ms;
    Child child(image);
    require(child.prepare_until(due),"reviewed worker real App did not reach Ready");
    wire::Routes parent;
    WorkerMux socket({2,2048,4096,1,2,1,256});
    struct HostLane {
        std::string body,result;
        std::uint64_t sequence=1;
        std::size_t sent=0;
        std::uint32_t marker=0;
        bool finished=false,done=false,diagnostic=false;
    };
    std::array<HostLane,2> lanes{};
    constexpr K a{0,1},b{1,1},fresh{0,2};
    std::optional<wire::lookup::Identity> pending;
    bool returned=false, observed_backpressure=false;
    unsigned provider_calls=0;

    auto enqueue=[&](const MuxPacket& packet) {
        const auto bytes=encode_mux(packet);
        return socket.accept(bytes,packet.direction);
    };
    auto deliver=[&](K key,F kind,std::span<const std::uint8_t> body={}) {
        auto& sequence=lanes.at(key.slot).sequence;
        const MuxPacket packet{key,D::HostToWorker,sequence,kind,body};
        require(parent.enqueue(packet,Child::Clock::now(),[&](const auto& p){return enqueue(p)==MuxResult::Accepted;}),
                "reviewed worker test host frame was refused");
        auto frame=socket.pop(key,D::HostToWorker);
        require(frame && child.input({key,D::HostToWorker,sequence++,frame->kind,frame->body}),
                "reviewed dynamic worker rejected exact host frame");
    };
    auto start=[&](K key,std::string target,std::string body) {
        nvm::ServerRequest request;
        request.kind=nvm::ServerRequest::request;
        request.method="POST";
        request.target=std::move(target);
        request.scheme="http";
        request.body_length=-1;
        request.headers={{"content-length",std::to_string(body.size())}};
        const auto encoded=encode_assign(request);
        const MuxPacket assign{key,D::HostToWorker,0,F::Assign,encoded};
        require(enqueue(assign)==MuxResult::Accepted,"reviewed dynamic fixture Assign refused");
        const auto frame=socket.pop(key,D::HostToWorker);
        const auto decoded=frame?decode_assign(frame->body):std::nullopt;
        require(decoded && parent.begin(key,due,body.size(),Child::Clock::now()) && child.assigned(key,*decoded,due),
                "reviewed dynamic App did not accept bounded Assign");
        lanes[key.slot]=HostLane{};
        lanes[key.slot].body=std::move(body);
    };
    start(a,"/?lookup",std::string("a\0z",3));

    bool second_started=false, replacement_started=false;
    for (unsigned turn=0;turn<8192 && Child::Clock::now()<due;++turn) {
        require(child.step(),"reviewed dynamic worker failed a canonical App step");
        std::optional<K> received;
        const auto pumped=child.pump([&](const MuxPacket& packet) {
            auto result=MuxResult::Protocol;
            const auto accepted=parent.enqueue(packet,Child::Clock::now(),[&](const auto& p) {
                result=enqueue(p);
                return result==MuxResult::Accepted;
            });
            if (accepted) received=packet.key;
            return result;
        });
        require(pumped!=Child::Pump::Failed,"reviewed dynamic worker could not queue a typed frame");
        if (!received) continue;
        const auto key=*received;
        auto& lane=lanes.at(key.slot);
        if (key==b && lane.marker && !lane.finished && !observed_backpressure &&
            parent.snapshot(key)->response_bytes==0) {
            // If this committed frame was Head, the next normal attempt is
            // its writer Call. On earlier credit/marker work there may be no
            // outgoing action yet; in either case no speculative state moves.
            const auto before=parent.snapshot(key);
            bool blocked=false;
            const auto retry=child.pump([&](const MuxPacket& packet) {
                auto result=MuxResult::Protocol;
                (void)parent.enqueue(packet,Child::Clock::now(),[&](const auto& p) {
                    result=enqueue(p);
                    return result==MuxResult::Accepted;
                });
                if (packet.key==key && result==MuxResult::Backpressure) blocked=true;
                return result;
            });
            require(retry==Child::Pump::Idle && parent.snapshot(key)==before,
                    "real NWM2 backpressure advanced reviewed worker Call");
            observed_backpressure=blocked;
        }
        const auto frame=socket.pop(key,D::WorkerToHost);
        require(frame.has_value(),"reviewed dynamic fixture lost physical queue frame");
        const std::span<const std::uint8_t> bytes(frame->body);
        if (frame->kind==F::Call) {
            if (const auto credit=wire::credit::decode_credit(bytes)) {
                require(credit->offset==lane.sent && lane.sent<lane.body.size(),"worker-issued credit did not track input");
                deliver(key,F::Return,bytes);
                const std::array<std::uint8_t,1> fragment{static_cast<std::uint8_t>(lane.body[lane.sent++])};
                deliver(key,F::BodyChunk,fragment); // Deliberately smaller than credit.
                if (lane.sent==lane.body.size()) deliver(key,F::BodyEnd);
            } else if (const auto mark=wire::admission(bytes)) {
                lane.marker=mark->call;
                require(lane.marker==lane.body.size()+1,"admission Call did not follow all actual credits");
                deliver(key,F::Return,bytes);
            } else if (bytes.size()==wire::lookup::call_bytes) {
                const auto id=wire::lookup::identity(bytes.first<52>());
                require(key==a && !pending && id.call==lane.marker+1 && mux::read_le(bytes.subspan(52,8))==7,
                        "actual VM lookup did not follow dynamically numbered admission");
                pending=id;
                ++provider_calls;
                start(b,"/?peer","de");
                second_started=true;
            } else {
                const auto ack=wire::stream::decode_bounded(bytes,wire::call_limit);
                require(ack && ack->success && !(key==a && cancel_lookup),"unowned writer Call in dynamic worker test");
                deliver(key,F::Return,bytes);
                lane.finished=ack->receipt.kind==L::Kind::Finish;
            }
        } else if (frame->kind==F::Head) {
            const auto head=decode_head(bytes);
            require(head.has_value(),"reviewed dynamic worker provided malformed response head");
            lane.diagnostic=head->status==503;
            require(lane.diagnostic==(cancel_lookup && key==a),"unexpected reviewed dynamic response status");
        } else if (frame->kind==F::BodyChunk) {
            lane.result.append(bytes.begin(),bytes.end());
        } else if (frame->kind==F::Done) {
            lane.done=true;
            require((lane.finished || (lane.diagnostic && lane.result.empty())) &&
                    parent.retire(key,[&](K exact){return socket.retire(exact);}) &&
                    child.retire(key,[&](K exact){return exact==key;}),
                    "reviewed dynamic endpoint did not retire real queue and actual App route");
            if (key==b) {
                require(lane.result=="/?peer:11:2:201:no-lookup|done" && pending && !lanes[0].done && !returned,
                        "lookup-free peer did not finish exact bytes while A's wire lookup was pending");
                returned=true;
                if (cancel_lookup) deliver(a,F::Cancel);
                const auto lookup=wire::lookup::encode(wire::lookup::Reply{
                    *pending,cancel_lookup?wire::lookup::Result{wire::lookup::Error::Cancelled}:
                                           wire::lookup::Result{std::int64_t{-42}}});
                deliver(a,F::Return,lookup);
            } else if (key==a) {
                require(returned && (cancel_lookup?lane.result.empty():lane.result=="/?lookup:12:3:219:value:-42|done"),
                        "first dynamic route returned wrong signed result or stale cancellation output");
                const auto stale=wire::lookup::encode(wire::lookup::Reply{*pending,wire::lookup::Error::Cancelled});
                require(!parent.observe({a,D::HostToWorker,1,F::Return,stale},Child::Clock::now()),
                        "prior generation Return touched retired route");
                start(fresh,"/?peer","f");
                replacement_started=true;
            } else if (key==fresh) {
                const auto expected=cancel_lookup?"/?peer:12:1:102:no-lookup|done":"/?peer:13:1:102:no-lookup|done";
                require(lane.result==expected && provider_calls==1 && second_started && replacement_started &&
                        observed_backpressure && child.drain_idle_until(due)==Child::App::Drain::Completed,
                        "successive dynamic route lost same App state or actual structured drain");
                return;
            }
        } else require(frame->kind==F::BodyEnd,"unexpected dynamic worker frame");
    }
    throw std::runtime_error("reviewed dynamic worker missed bounded same-App terminal");
}

} // namespace neura::server::lookup_prepared_fixture
