#ifdef NEURA_PRIVATE_LOOKUP_BRIDGE
#include "server/private_lookup_relay.hpp"
#include "server/scoped_lookup_child_bridge.hpp"
#include "util/sha256.hpp"
#include <sqlite3.h>
#include <future>
#include "lookup_prepared_fixture.hpp"
#include "lookup_prepared_overlap.hpp"
#endif
#include "server/scoped_lookup_profile.hpp"
#include "server/scoped_lookup_wire.hpp"
#include "server/scoped_lookup_vm.hpp"
#include "server/scoped_stream_profile.hpp"

#include "nvr/format.hpp"

#include <fstream>
#include <iostream>
#include <iterator>



#ifdef NEURA_PRIVATE_LOOKUP_BRIDGE
namespace neura::server::private_lookup {
class OwnerProbe {
    static inline std::atomic<bool> read_, release_;
    static inline std::atomic<unsigned> reads_;
    static nvm::HostCompletion load(nvm::HostValue input) {
        auto actual = read_catalog(std::move(input));
        ++reads_;
        read_ = true;
        if (!wait([] { return release_.load(); })) throw std::runtime_error("lookup fixture hold expired");
        return actual;
    }
public:
    template<class Check> static bool wait(Check predicate) {
        const auto bound = Owner::Clock::now() + std::chrono::seconds(2);
        do {
            if (predicate()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (Owner::Clock::now() < bound);
        return false;
    }
    static bool read() { return read_; }
    static unsigned reads() { return reads_; }
    static void release() { release_ = true; }
    static Owner open(std::string bytes, std::uint64_t generation=1) {
        read_ = release_ = false;
        reads_ = 0;
        const auto pin = util::sha256_hex(bytes);
        return Owner(generation, std::move(bytes), pin, load);
    }
};
} // namespace neura::server::private_lookup
#endif

namespace neura::server {

class ScopedLookupVmProbe {
    using VM = ScopedLookupVm;
    using Clock = VM::Clock;
    using Op = VM::Op;

    static void require(bool ok, const char* message) {
        if (!ok) throw std::runtime_error(message);
    }
    static void advance(VM& vm, unsigned tries, auto observe) {
        for (unsigned turn = 0; turn < tries; ++turn) {
            const auto e = vm.advance();
            if (!e) continue;
            require(e->kind != nvm::Event::Kind::Trapped && e->kind != nvm::Event::Kind::Completed && !e->timer,
                    "receipt fixture stopped or used an unsupported timer");
            if (observe(*e)) return;
        }
        throw std::runtime_error("receipt fixture failed to progress within its deterministic turn bound");
    }
    static VM::Offer lookup(VM& vm) {
        const auto route = vm.enqueue("/?lookup", Clock::now() + std::chrono::seconds(2), "c");
        require(route.has_value(), "could not admit fixture route");
        (void)vm.assign_next();
        std::optional<VM::Offer> staged;
        advance(vm, 2048, [&](const auto& event) {
            if (vm.is(event, Op::Receive)) (void)vm.assign_next();
            else if (vm.is(event, Op::Permit)) require(vm.permit(), "authoritative lookup permit failed");
            else if (vm.is(event, Op::Lookup)) {
                staged = vm.stage_lookup();
                require(staged && staged->receipt.request == *route && staged->key == 7 && !vm.stage_lookup(),
                        "actual VM event did not mint exactly one scoped read");
                return true;
            }
            return false;
        });
        return *staged;
    }
    static void closed(VM& vm, VM::R::Key route) {
        if (auto done = vm.take(route)) {
            require(done->result == VM::R::Result::Cancelled, "logical cancellation did not retire route");
            return;
        }
        advance(vm, 2048, [&](const auto& event) {
            if (event.kind == nvm::Event::Kind::Cancel ||
                (event.kind == nvm::Event::Kind::HostRequest && !vm.is(event, Op::Receive)))
                throw std::runtime_error("unexpected host event after exact lookup cancellation (task " +
                                         std::to_string(event.task) + ")");
            const auto done = vm.take(route);
            if (!done) return false;
            require(done->result == VM::R::Result::Cancelled, "logical cancellation did not retire route");
            return true;
        });
    }

    static void observe_value(VM& vm, const VM::Offer& good) {
        advance(vm, 2048, [&](const auto& event) {
            if (vm.is(event, Op::Open)) {
                const auto& arg = event.request.arguments;
                require(arg.size() == 2 && arg[1].bits == 200 &&
                        vm.vm_.scoped_host_request_scope(event.task,event.request.sequence) == good.receipt.owner.scope,
                        "expected only in-memory diagnostic Open after lookup");
                // Test-only acknowledgement to observe application bytes;
                // no production output, writer lease, or HTTP success.
                vm.vm_.deliver(event.request.sequence, nvm::HostCompletion::ok());
            } else if (vm.is(event, Op::Chunk)) {
                const auto& arg = event.request.arguments;
                require(arg.size() == 2 && arg[1].bytes == "/?lookup:11:1:99:value:-42",
                        "actual SDK App did not observe exact signed value or cancellation isolation");
                return true;
            }
            return false;
        });
    }

public:
    static void test(ScopedLookupProfileV4 profile) {
        using State = VM::Return;
        VM vm(profile);
        const auto old = lookup(vm);
        auto mismatched = old;
        ++mismatched.receipt.owner.scope;
        require(vm.complete(mismatched, std::int64_t{9}) == State::Stale &&
                vm.cancel(old.receipt.request), "wrong scope consumed live receipt or cancel failed");
        advance(vm, 2048, [&](const auto& event) {
            if (event.kind != nvm::Event::Kind::Cancel) return false;
            require(event.sequence == old.receipt.sequence, "VM Cancel did not match exact lookup sequence");
            require(vm.consume_cancel(), "actual VM Cancel did not retire lookup event");
            return true;
        });
        require(!vm.take(old.receipt.request) && vm.complete(old, std::int64_t{9}) == State::Retired &&
                vm.complete(old, std::int64_t{9}) == State::Stale,
                "late Return gave a value to cancelled lookup or retired twice");
        closed(vm, old.receipt.request);

        const auto good = lookup(vm);
        require(vm.complete(old, std::int64_t{9}) == State::Stale &&
                vm.complete(good, std::int64_t{-42}) == State::Delivered &&
                vm.complete(good, scoped_lookup_wire::Error::Rejected) == State::Stale,
                "live lookup did not deliver exactly one checked signed result");
        observe_value(vm,good);
        // A separate fixture proves cancel after delivery without assuming
        // that cooperative cancellation undoes already committed VM work.
        VM after(std::move(profile));
        const auto race = lookup(after);
        require(after.complete(race, scoped_lookup_wire::Error::Busy) == State::Delivered &&
                after.cancel(race.receipt.request) &&
                after.complete(race, std::int64_t{12}) == State::Stale,
                "cancel after logical result allowed a replacement Return");
    }

#ifdef NEURA_PRIVATE_LOOKUP_BRIDGE


    class OverlapChild final : public worker::PreparedScopedFixture {
        using Writer=ScopedStreamLease;
        using FrameKind=worker::FrameKind;
        using Key=worker::MuxKey;
        using Bridge=ScopedLookupChildBridge;
        using Message=scoped_stream_wire::Message;
        struct Lane {
            Clock::time_point due{};
            std::string name, body;
            std::optional<ScopedAppStreams::Admission> route;
            std::optional<VM::R::Receipt> owner;
            std::optional<VM::Offer> lookup;
            struct Write { Writer::Offer offer; Message message; bool framed=false, sent=false; };
            std::optional<Write> write;
            std::optional<std::uint64_t> cancel_sequence;
            bool vm_cancelled=false, cancelled_return=false, aborted=false, report_head=false, report_end=false;
            std::uint32_t call=0;
            bool input=false, mark_sent=false, permitted=false, lookup_sent=false, finish=false, done=false, retired=false;
        };
    public:
        OverlapChild(int fd,std::shared_ptr<const nvr::Image> image,std::size_t count)
            : channel_(fd,worker::PeerRole::Worker),
              vm_(ScopedLookupProfileV4::verify(std::move(image)),VM::Output::ScopedWriter), bridge_(vm_) {
            require(count==worker::MuxClock::anchor_count,"overlap wrong anchor capacity");
        }
        int wake_descriptor() const override { return wake_.watch().descriptor(); }
        void check_ready(Clock::time_point deadline) override {
            advance(vm_,2048,[&](const auto&) {
                require(Clock::now()<deadline,"overlap compiled App startup expired");
                return std::ranges::all_of(vm_.receives_,[](const auto& receive){return receive.has_value();});
            });
        }
        bool run(Clock::time_point cutoff) override {
            using namespace lookup_overlap_fixture;
            cutoff=std::min(cutoff,Clock::now()+4s);
            bank_=anchors(channel_,cutoff,anchor_);
            while (Clock::now()<cutoff) {
                if (auto next=channel_.read()) input(*next);
                if (channel_.eof) {
                    if (!std::ranges::all_of(lanes_,[](const auto& lane){return lane.retired;})) return false;
                    return !lanes_[0].cancel_sequence || drain_app(cutoff);
                }
                (void)vm_.assign_next();
                if (const auto e=vm_.advance()) step(*e);
                for (auto& lane:lanes_) {
                    if (lane.route && !lane.owner) lane.owner=vm_.last_assignment(lane.route->key);
                }
                if (!channel_.socket.writing()) {
                    for (std::size_t i=0;i<lanes_.size();++i) {
                        const auto index=(cursor_+i)%lanes_.size();
                        if (output({static_cast<std::uint32_t>(index),1},lanes_[index])) {
                            cursor_=(index+1)%lanes_.size();
                            break;
                        }
                    }
                }
                channel_.write();
                for (std::uint32_t i=0;i<lanes_.size();++i) {
                    auto& lane=lanes_[i];
                    if (lane.done && !lane.retired && channel_.socket.retire({i,1})) lane.retired=true;
                }
                if (!channel_.socket.writing()) channel_.idle();
            }
            return false;
        }
    private:
        void input(const lookup_prepared_fixture::Pipe::Incoming& in) {
            using namespace lookup_overlap_fixture;
            auto& l=lanes_.at(in.key.slot);
            if (in.frame.kind==FrameKind::Assign) {
                const auto request=worker::decode_assign(in.frame.body);
                const auto before=Clock::now();
                const auto now=worker::MuxClock::now();
                require(l.name.empty() && request && request->kind==nvm::ServerRequest::request && request->method=="POST" &&
                        request->target==(in.key.slot==0?"/?lookup":"/?peer") && request->body_length==1 && in.deadline && now,
                        "overlap Assign was outside exact fixture");
                const auto due=worker::MuxClock::anchored_due(anchor_,*now,bank_,*in.deadline);
                require(due && *due>*now && *due-*now<=2'000'000'000ULL,"overlap Assign expired");
                l.due=before+std::chrono::nanoseconds(*due-*now);
                l.name=request->target;
            } else if (in.frame.kind==FrameKind::BodyChunk) {
                require(!l.name.empty() && l.body.empty() && !l.input && in.frame.body.size()==1 &&
                        in.frame.body[0]==static_cast<unsigned>('c'+in.key.slot),"overlap invalid staged body");
                l.body.push_back(static_cast<char>(in.frame.body[0]));
            } else if (in.frame.kind==FrameKind::BodyEnd) {
                require(!l.input && l.body.size()==1,"overlap incomplete input");
                l.input=true;
                l.route=vm_.enqueue_stream(l.name,l.due,std::move(l.body));
                require(l.route && l.route->writer->claim_writer(),"overlap no independent writer route");
            } else if (in.frame.kind==FrameKind::Cancel) {
                require(in.key.slot==0 && l.lookup_sent && l.lookup && !l.cancel_sequence &&
                        !l.write && !l.finish && l.route->writer->terminal()==Writer::Terminal::Pending &&
                        Clock::now()<l.due && bridge_.cancel(in.key),"unsupported or stale outer lookup Cancel");
                l.cancel_sequence=l.lookup->receipt.sequence;
            } else if (in.frame.kind==FrameKind::Return) {
                if (!l.permitted) {
                    require(l.mark_sent && l.owner && mark(*l.owner)==in.frame.body,"overlap wrong admission ACK");
                    l.permitted=true;
                } else if (l.lookup_sent && l.lookup) {
                    const worker::MuxPacket packet{in.key,Direction::HostToWorker,0,FrameKind::Return,in.frame.body};
                    if (l.cancel_sequence) {
                        const auto& r=l.lookup->receipt;
                        const wire::Identity id{lookup_call,r.request.slot,r.request.domain,r.request.generation,
                                                r.owner.task,r.owner.scope,r.sequence};
                        const auto reply=wire::decode_reply(packet,in.key,id);
                        require(reply && std::get_if<wire::Error>(&reply->result) &&
                                std::get<wire::Error>(reply->result)==wire::Error::Cancelled &&
                                bridge_.receive(packet)==VM::Return::Retired && !bridge_.outstanding(in.key),
                                "outer lookup Cancel did not retire exactly its cancelled Return");
                        l.cancelled_return=true;
                    } else require(bridge_.receive(packet)==VM::Return::Delivered,"overlap lookup Return not owned");
                    l.lookup.reset();
                } else {
                    const auto ack=stream_wire::decode(in.frame.body,true);
                    require(l.write && l.write->sent && ack && *ack==l.write->message &&
                            l.route->writer->complete(ack->receipt,ack->success),"overlap writer Return not exact");
                    l.finish=l.write->offer.receipt.kind==Writer::Kind::Finish;
                    l.write.reset();
                }
            } else throw std::runtime_error("overlap fixture unsupported input frame");
        }
        void step(const nvm::Event& e) {
            require(!e.timer && e.kind!=nvm::Event::Kind::Trapped && e.kind!=nvm::Event::Kind::Completed,
                    "overlap fixture stopped or used a timer before exact completion");
            if (e.kind==nvm::Event::Kind::Cancel) {
                auto& a=lanes_[0];
                require(a.cancel_sequence==e.sequence && !a.vm_cancelled && vm_.consume_cancel(),
                        "canonical VM Cancel targeted wrong or retired lookup scope");
                a.vm_cancelled=true;
            } else if (vm_.is(e,Op::Permit)) require(vm_.permit(),"overlap guest Permit refused");
            else if (vm_.is(e,Op::Lookup)) {
                const auto offer=vm_.stage_lookup();
                auto& a=lanes_[0];
                require(offer && a.route && offer->receipt.request==a.route->key && !a.lookup && !a.lookup_sent,
                        "lookup-free peer or duplicate lookup tried provider");
                a.lookup=*offer;
            } else if (e.kind==nvm::Event::Kind::HostRequest && !vm_.is(e,Op::Receive)) {
                require(vm_.offer_stream(),"overlap guest writer offer refused");
            }
        }
        bool drain_app(Clock::time_point cutoff) {
            // Only after both actual route/stream leases have retired and
            // the wire has half-closed. Do not abort the root to simulate a drain.
            require(vm_.streams_.quiescent(),"outer cancellation left a scoped route at drain");
            vm_.streams_.begin_drain(cutoff);
            for (unsigned turn=0;turn<2048 && Clock::now()<cutoff;++turn) {
                for (auto& idle:vm_.receives_) {
                    if (!idle) continue;
                    require(vm_.is(*idle,Op::Receive) &&
                            vm_.vm_.scoped_host_request_scope(idle->task,idle->request.sequence),
                            "outer drain could not identify an idle Receive");
                    vm_.vm_.deliver(idle->request.sequence,nvm::HostCompletion::failed({nvm::host_error::cancelled,{},{}}));
                    idle.reset();
                }
                const auto event=vm_.advance();
                if (!event) continue;
                if (event->kind==nvm::Event::Kind::Completed) return event->status==0;
                require(!event->timer && event->kind!=nvm::Event::Kind::Trapped &&
                        event->kind!=nvm::Event::Kind::Cancel &&
                        (event->kind!=nvm::Event::Kind::HostRequest || vm_.is(*event,Op::Receive)),
                        "outer structured drain encountered a non-idle effect");
            }
            return false;
        }
        bool output(Key key,Lane& l) {
            using namespace lookup_overlap_fixture;
            if (!l.owner || l.done) return false;
            if (!l.mark_sent) {
                l.mark_sent=channel_.send(key,FrameKind::Call,mark(*l.owner));
                if (l.mark_sent) l.call=marker_call;
                return l.mark_sent;
            }
            if (!l.permitted) return false;
            if (l.cancel_sequence) {
                if (!l.vm_cancelled || !l.cancelled_return) return false;
                if (!l.aborted) {
                    const auto terminal=vm_.take_stream(l.route->key);
                    if (!terminal) return false;
                    require(*terminal==Writer::Terminal::AbortedBeforePublication,"cancelled A had already published writer output");
                    l.aborted=true;
                }
                // Terminal diagnostics, not a fabricated App Open or Finish.
                if (!l.report_head) return l.report_head=channel_.send(key,FrameKind::Head,worker::encode_head({503,{},0}));
                if (!l.report_end) return l.report_end=channel_.send(key,FrameKind::BodyEnd);
                return l.done=channel_.send(key,FrameKind::Done);
            }
            if (l.lookup && !l.lookup_sent) {
                require(bridge_.bind(key,lookup_call,*l.lookup) &&
                        bridge_.pump(key,channel_.sequence.at(key.slot),[&](const auto& p){return channel_.queue(p);})==Bridge::Send::Queued,
                        "overlap failed to queue canonical lookup");
                l.call=lookup_call;
                return l.lookup_sent=true;
            }
            if (l.lookup) return false;
            if (l.finish) {
                const auto retired=vm_.take_stream(l.route->key);
                if (!retired) return false;
                require(*retired==Writer::Terminal::Complete,"overlap writer failed exact scoped close");
                require(channel_.send(key,FrameKind::Done),"overlap Done could not queue");
                return l.done=true;
            }
            if (!l.write) {
                const auto offer=l.route->writer->take();
                if (!offer) return false;
                require(offer->receipt.request==l.owner->request && offer->receipt.scope==l.owner->owner &&
                        l.route->writer->authorize(offer->receipt),"overlap writer lost receipt ownership");
                l.write.emplace(Lane::Write{*offer,{++l.call,offer->receipt,true}});
            }
            auto& write=*l.write;
            if (!write.framed) {
                const auto kind=write.offer.receipt.kind;
                if (kind==Writer::Kind::Open)
                    write.framed=channel_.send(key,FrameKind::Head,worker::encode_head({200,{},-1}));
                else if (kind==Writer::Kind::Chunk)
                    write.framed=channel_.send(key,FrameKind::BodyChunk,{
                        reinterpret_cast<const std::uint8_t*>(write.offer.bytes.data()),write.offer.bytes.size()});
                else write.framed=channel_.send(key,FrameKind::BodyEnd);
                return write.framed;
            }
            if (write.sent) return false;
            return write.sent=channel_.send(key,FrameKind::Call,stream_wire::encode(write.message));
        }
        lookup_overlap_fixture::Channel channel_;
        VM vm_;
        Bridge bridge_;
        std::array<Lane,2> lanes_{};
        std::size_t cursor_=0;
        worker::MuxClock::Anchors bank_{};
        std::uint64_t anchor_=0;
        nvm::ReactorWakeup wake_{1};
    };

    class PreparedChild final : public worker::PreparedScopedFixture {
    public:
        PreparedChild(int fd, std::shared_ptr<const nvr::Image> image, std::size_t count)
            : pipe_(fd,worker::PeerRole::Worker,Clock::now()+std::chrono::seconds(4)),
              vm_(ScopedLookupProfileV4::verify(std::move(image))), bridge_(vm_) {
            require(count == worker::MuxClock::anchor_count,"invalid lookup fixture anchor count");
        }
        int wake_descriptor() const override { return wake_.watch().descriptor(); }
        void check_ready(Clock::time_point until) override {
            advance(vm_,2048,[&](const auto&) {
                require(Clock::now()<until,"lookup fixture expired during verified VM startup");
                return std::ranges::all_of(vm_.receives_,[](const auto& e) { return e.has_value(); });
            });
        }
        bool run(Clock::time_point watchdog) override {
            using namespace lookup_prepared_fixture;
            pipe_.bound = std::min(watchdog,Clock::now()+4s);
            std::uint64_t seed{};
            require(::getrandom(&seed,sizeof(seed),GRND_NONBLOCK)==sizeof(seed),"lookup fixture anchor entropy failed");
            worker::MuxClock::Anchors bank;
            seed = (seed & 0x00ff'ffff'ffff'ffffULL) + 1;
            for (auto& token : bank) token = seed++;
            const auto anchor = worker::MuxClock::now();
            require(anchor.has_value(),"lookup fixture missing monotonic anchor");
            send_anchors(pipe_,bank);

            std::size_t served=0;
            while (const auto envelope=pipe_.next_assignment()) {
                serve_one(*envelope,*anchor,bank);
                ++served;
            }
            return served>0 && served<=lookup_prepared_fixture::route_limit;
        }
    private:
        using Bridge = ScopedLookupChildBridge;
        void serve_one(const lookup_prepared_fixture::Pipe::Incoming& envelope,std::uint64_t anchor,
                       worker::MuxClock::Anchors& bank) {
            using namespace lookup_prepared_fixture;
            const auto route = envelope.key;
            const auto request = worker::decode_assign(envelope.frame.body);
            const auto before = Clock::now();
            const auto sample = worker::MuxClock::now();
            require(request && request->kind==nvm::ServerRequest::request && request->method=="POST" &&
                    request->target=="/?lookup" && request->body_length==1 && envelope.deadline && sample,
                    "lookup fixture rejected Assign");
            const auto due = worker::MuxClock::anchored_due(anchor,*sample,bank,*envelope.deadline);
            require(due && *due>*sample && *due-*sample <= 2'000'000'000ULL,"lookup fixture original deadline invalid");
            const auto deadline = before+std::chrono::nanoseconds(*due-*sample);
            const auto data = pipe_.read(FrameKind::BodyChunk);
            const auto end = pipe_.read(FrameKind::BodyEnd);
            require(data.frame.body.size()==1 && data.frame.body[0]>='c' && data.frame.body[0]<='e' && end.frame.body.empty(),
                    "lookup fixture invalid staged body");
            const auto route_key = vm_.enqueue(request->target,deadline,std::string(1,static_cast<char>(data.frame.body[0])));
            require(route_key.has_value(),"lookup fixture could not queue real VM route");
            if (!vm_.assign_next()) {
                advance(vm_,2048,[&](const auto& event) {
                    require(event.kind!=nvm::Event::Kind::Cancel &&
                            (event.kind!=nvm::Event::Kind::HostRequest || vm_.is(event,Op::Receive)),
                            "lookup fixture saw unrelated host effect before successor Receive");
                    return vm_.is(event,Op::Receive) && vm_.assign_next();
                });
            }
            const auto assigned = vm_.last_assignment(*route_key);
            require(assigned.has_value(),"lookup fixture lost exact assignment receipt");
            const auto marker = mark(*assigned);
            pipe_.send(FrameKind::Call,marker);
            require(pipe_.read(FrameKind::Return).frame.body==marker,"lookup marker lacked exact owner ACK");

            std::optional<VM::Offer> offered;
            advance(vm_,2048,[&](const auto& event) {
                if (vm_.is(event,Op::Permit)) require(vm_.permit(),"lookup prepared worker lost permitted receipt");
                else if (vm_.is(event,Op::Lookup)) {
                    offered = vm_.stage_lookup();
                    require(offered && offered->receipt.request==*route_key &&
                            offered->receipt.owner==assigned->owner && offered->receipt.sequence>assigned->sequence,
                            "lookup receipt mismatched admitted identity");
                    return true;
                }
                return false;
            });
            require(bridge_.bind(route,lookup_call,*offered) &&
                    bridge_.pump(route,pipe_.sequence,[&](const auto& packet) { return pipe_.try_queue(packet); })==Bridge::Send::Queued,
                    "lookup fixture could not queue Call");
            pipe_.flush();
            auto answer = pipe_.read(FrameKind::Return,FrameKind::Cancel);
            bool cancelled = answer.frame.kind==FrameKind::Cancel;
            if (cancelled) {
                require(bridge_.cancel(route),"lookup fixture Cancel lacked exact outgoing route");
                advance(vm_,2048,[&](const auto& e) {
                    if (e.kind!=nvm::Event::Kind::Cancel) return false;
                    require(e.sequence==offered->receipt.sequence && vm_.consume_cancel(),"lookup fixture Cancel named wrong VM wait");
                    return true;
                });
                answer=pipe_.read(FrameKind::Return);
            }
            const auto status=bridge_.receive({route,worker::Direction::HostToWorker,0,FrameKind::Return,answer.frame.body});
            require(status==(cancelled ? VM::Return::Retired : VM::Return::Delivered) &&
                    !bridge_.outstanding(route),"prepared lookup Return failed exact settlement");
            if (cancelled) {
                closed(vm_,offered->receipt.request);
                pipe_.send(FrameKind::Head,worker::encode_head({503,{},0}));
            } else {
                send_diagnostic_output(*offered);
            }
            pipe_.send(FrameKind::BodyEnd);
            pipe_.send(FrameKind::Done);
            require(pipe_.retire(),"lookup fixture route not physically retired");
        }
        void send_diagnostic_output(const VM::Offer& offer) {
            using namespace lookup_prepared_fixture;
            std::string body;
            bool opened = false;
            advance(vm_,2048,[&](const auto& e) {
                if (!vm_.is(e,Op::Open) && !vm_.is(e,Op::Chunk) && !vm_.is(e,Op::Close)) return false;
                const auto& values = e.request.arguments;
                require(!values.empty() &&
                        vm_.vm_.scoped_host_request_scope(e.task,e.request.sequence)==offer.receipt.owner.scope &&
                        e.task==offer.receipt.owner.task,"fixture output escaped request scope");
                if (vm_.is(e,Op::Open)) {
                    require(!opened && values.size()==2 && values[1].bits==200,"invalid fixture Open");
                    opened=true;
                } else if (vm_.is(e,Op::Chunk)) {
                    require(opened && values.size()==2 && values[1].bytes.size()<=256-body.size(),"invalid fixture Chunk");
                    body+=values[1].bytes;
                } else {
                    require(opened && values.size()==1,"invalid fixture Close");
                    vm_.vm_.deliver(e.request.sequence,nvm::HostCompletion::ok());
                    return true;
                }
                vm_.vm_.deliver(e.request.sequence,nvm::HostCompletion::ok());
                return false;
            });
            advance(vm_,2048,[&](const auto&) {
                const auto finished = vm_.take(offer.receipt.request);
                if (!finished) return false;
                require(finished->result==VM::R::Result::Unanswered,"diagnostic fixture impersonated an HTTP writer");
                return true; // Observe bounded output only after its structured scope ends.
            });
            pipe_.send(FrameKind::Head,worker::encode_head({200,{},static_cast<std::int64_t>(body.size())}));
            pipe_.send(FrameKind::BodyChunk,{reinterpret_cast<const std::uint8_t*>(body.data()),body.size()});
        }
        lookup_prepared_fixture::Pipe pipe_;
        VM vm_;
        Bridge bridge_;
        nvm::ReactorWakeup wake_{1};
    };

public:
    static int prepared_child(int argc,char** argv) {
        return worker::run_prepared_lookup_transport_fixture(argc,argv,[](
            int fd,std::shared_ptr<const nvr::Image> image,std::size_t count)
                ->std::unique_ptr<worker::PreparedScopedFixture> {
            return std::make_unique<PreparedChild>(fd,std::move(image),count);
        });
    }


    static int overlap_child(int argc,char** argv) {
        return worker::run_prepared_lookup_overlap_fixture(argc,argv,[](
           int fd,std::shared_ptr<const nvr::Image> image,std::size_t capacity)
              ->std::unique_ptr<worker::PreparedScopedFixture> {
            return std::make_unique<OverlapChild>(fd,std::move(image),capacity);
        });
    }

    static void outer_overlap(const char* path,bool cancel_lookup=false) {
        using namespace lookup_overlap_fixture;
        using worker::PreparedMuxProcess;
        using Host=private_lookup::Relay;
        using Gate=private_lookup::OwnerProbe;
        const auto hash=util::sha256_file(path);
        require(hash.has_value(),"overlap fixture cannot hash compiled App");
        worker::ImageDigest digest{};
        auto digit=[](char c){return c>='a'?c-'a'+10:c-'0';};
        for (std::size_t n=0;n<digest.size();++n)
            digest[n]=static_cast<std::uint8_t>((digit(hash->hex[2*n])<<4)|digit(hash->hex[2*n+1]));
        const auto sealed=worker::PreparedMuxImage::pin(path,digest);
        const auto startup=Clock::now()+2s;
        auto process=PreparedMuxProcess::start_lookup_overlap_fixture(sealed,startup);
        const auto pid=process.pid();
        const auto bank=process.receive_anchors(startup);
        Channel remote(process.release_socket(),worker::PeerRole::Host);
        const auto cutoff=Clock::now()+3s;

        sqlite3* db=nullptr;
        const auto opened=sqlite3_open(":memory:",&db);
        std::unique_ptr<sqlite3,decltype(&sqlite3_close)> close(db,sqlite3_close);
        require(opened==SQLITE_OK && sqlite3_exec(db,"CREATE TABLE catalog(key INTEGER PRIMARY KEY,value INTEGER);"
                "INSERT INTO catalog VALUES(7,-42)",nullptr,nullptr,nullptr)==SQLITE_OK,"outer overlap catalog setup failed");
        sqlite3_int64 size=0;
        std::unique_ptr<unsigned char,decltype(&sqlite3_free)> bytes(sqlite3_serialize(db,"main",&size,0),sqlite3_free);
        require(bytes && size>0 && size<=static_cast<sqlite3_int64>(private_lookup::catalog_limit),"outer overlap catalog bounds");
        close.reset();
        auto provider=Gate::open({reinterpret_cast<const char*>(bytes.get()),static_cast<std::size_t>(size)},
                                 static_cast<std::uint64_t>(pid));
        struct Unhold { ~Unhold(){Gate::release();} } unhold;
        Host broker(provider);
        struct Lane {
            Clock::time_point deadline{};
            std::optional<wire::Admission> admitted;
            std::optional<std::vector<std::uint8_t>> ack;
            std::optional<Lease::Kind> frame;
            std::string chunk, body;
            std::uint64_t writer_sequence=0;
            std::uint32_t calls=0;
            unsigned input=0;
            bool started=false, ended=false, finished=false, done=false, aborted_head=false;
        };
        std::array<Lane,2> lanes{};
        bool lookup=false, released=false;
        bool withheld_peer_chunk=false, revoked=false, cancel_sent=false, cancel_return_sent=false;
        std::optional<wire::Identity> a_receipt;
        std::size_t cursor=0;

        auto input=[&](const Pipe::Incoming& in) {
            auto& l=lanes.at(in.key.slot);
            const auto& payload=in.frame.body;
            if (in.frame.kind==FrameKind::Call) {
                require(!l.ack,"overlap multiple outbound Return owners");
                if (!l.admitted) {
                    l.admitted=admission(in);
                    if (in.key.slot==1) {
                        require(lanes[0].admitted && l.admitted->domain==lanes[0].admitted->domain &&
                                l.admitted->slot!=lanes[0].admitted->slot && l.admitted->task!=lanes[0].admitted->task &&
                                l.admitted->scope!=lanes[0].admitted->scope,"outer overlap lost independent App scope identity");
                    }
                    l.calls=marker_call;
                    l.writer_sequence=l.admitted->minimum_sequence;
                    l.ack=payload;
                } else if (in.key.slot==0 && !lookup) {
                    const worker::MuxPacket p{in.key,Direction::WorkerToHost,0,FrameKind::Call,payload,in.deadline};
                    const auto parsed=wire::decode_call(p,*l.admitted);
                    require(parsed && parsed->key==7 && !l.frame &&
                            broker.accept(p,*l.admitted,provider.generation(),l.deadline)==Host::Intake::Staged,
                            "outer overlap invalid first lookup");
                    l.calls=lookup_call;
                    l.writer_sequence=parsed->id.sequence;
                    a_receipt=parsed->id;
                    lookup=true;
                } else {
                    const auto receipt=stream_wire::decode(payload,true);
                    const auto& owner=*l.admitted;
                    require(receipt && receipt->success && receipt->call==l.calls+1 && l.frame==receipt->receipt.kind &&
                            receipt->receipt.request==VM::R::Key{owner.domain,owner.generation,owner.slot} &&
                            receipt->receipt.scope==VM::R::Origin{owner.task,owner.scope} &&
                            receipt->receipt.sequence>l.writer_sequence,"outer overlap writer receipt attribution failed");
                    l.writer_sequence=receipt->receipt.sequence;
                    ++l.calls;
                    if (*l.frame==Lease::Kind::Chunk) {
                        l.body+=std::exchange(l.chunk,{});
                        if (cancel_lookup && in.key.slot==1 && !revoked) withheld_peer_chunk=true;
                    }
                    if (*l.frame==Lease::Kind::Finish) l.finished=true;
                    l.frame.reset();
                    l.ack=payload;
                }
            } else if (in.frame.kind==FrameKind::Done) {
                const bool aborted=cancel_lookup && in.key.slot==0;
                require((aborted ? (l.aborted_head && l.ended && !l.finished && !l.started && l.body.empty() &&
                                    cancel_sent && cancel_return_sent && lanes[1].ack && !lanes[1].done &&
                                    withheld_peer_chunk && broker.physical_debt())
                                 : l.finished) && !l.ack && !l.frame && remote.socket.retire(in.key),
                        "outer route bypassed exact writer Finish/cancel or packet retirement");
                l.done=true;
            } else {
                require(l.admitted && !l.frame && !l.ack && !l.ended,"outer overlap output had no incremental owner credit");
                if (cancel_lookup && in.key.slot==0) {
                    require(cancel_sent && cancel_return_sent && !l.started && !l.finished && l.body.empty(),
                            "cancelled A published App writer traffic");
                    if (in.frame.kind==FrameKind::Head) {
                        const auto diagnostic=worker::decode_head(payload);
                        require(!l.aborted_head && diagnostic && diagnostic->status==503 &&
                                diagnostic->body_length==0 && diagnostic->headers.empty(),
                                "cancelled A emitted non-diagnostic Head");
                        l.aborted_head=true;
                    } else if (in.frame.kind==FrameKind::BodyEnd) {
                        require(l.aborted_head && payload.empty(),"cancel diagnostic body was not empty");
                        l.ended=true;
                    } else throw std::runtime_error("cancelled A emitted streamed payload");
                } else if (in.frame.kind==FrameKind::Head) {
                    const auto header=worker::decode_head(payload);
                    require(!l.started && header && header->status==200 && header->body_length==-1,
                            "outer overlap writer did not open real 200 stream");
                    l.started=true;
                    l.frame=Lease::Kind::Open;
                } else if (in.frame.kind==FrameKind::BodyChunk) {
                    require(l.started && !payload.empty() && payload.size()<=Lease::chunk_limit &&
                            payload.size()<=Lease::bytes_limit-l.body.size(),"outer overlap writer chunk outside limits");
                    l.chunk.assign(payload.begin(),payload.end());
                    l.frame=Lease::Kind::Chunk;
                } else if (in.frame.kind==FrameKind::BodyEnd) {
                    require(l.started && payload.empty(),"outer overlap writer Finish missing status");
                    l.ended=true;
                    l.frame=Lease::Kind::Finish;
                } else throw std::runtime_error("outer overlap invalid writer frame");
            }
        };
        auto output=[&](std::uint32_t index) {
            auto& l=lanes[index];
            const MuxKey key{index,1};
            if (l.done) return false;
            if (l.ack) {
                if (cancel_lookup && index==1 && withheld_peer_chunk && !lanes[0].done) return false;
                if (!remote.send(key,FrameKind::Return,*l.ack)) return false;
                l.ack.reset();
                return true;
            }
            if (l.input==0) {
                if (index==1 && (!lookup || !Gate::read() || !broker.physical_debt())) return false;
                nvm::ServerRequest request;
                request.method="POST"; request.target=index==0?"/?lookup":"/?peer"; request.body_length=1;
                const auto now=worker::MuxClock::now();
                require(now.has_value(),"outer overlap original clock missing");
                l.deadline=Clock::now()+1700ms;
                const auto grant=worker::MuxClock::remaining(bank[index],*now+1'700'000'000ULL);
                require(grant && remote.send(key,FrameKind::Assign,worker::encode_assign(request),grant),
                        "outer overlap failed anchored ingress");
            } else if (l.input==1) {
                const std::array<std::uint8_t,1> bytes{static_cast<std::uint8_t>('c'+index)};
                if (!remote.send(key,FrameKind::BodyChunk,bytes)) return false;
            } else if (l.input==2) {
                if (!remote.send(key,FrameKind::BodyEnd)) return false;
            } else if (cancel_lookup && index==0 && withheld_peer_chunk && !cancel_return_sent) {
                if (!revoked) {
                    require(a_receipt && broker.physical_debt() && Gate::reads()==1 && !l.started && lanes[1].ack &&
                            broker.revoke(key,*a_receipt),"host did not revoke exact held A while B owned a Chunk");
                    revoked=true;
                }
                if (!cancel_sent) return cancel_sent=remote.send(key,FrameKind::Cancel);
                cancel_return_sent=broker.flush(key,[&](MuxKey credited,std::span<const std::uint8_t> body) {
                    const auto reply=wire::decode_reply({credited,Direction::HostToWorker,0,FrameKind::Return,body},key,*a_receipt);
                    require(reply && std::get_if<wire::Error>(&reply->result) &&
                            std::get<wire::Error>(reply->result)==wire::Error::Cancelled,"broker sent result for revoked A");
                    return remote.send(credited,FrameKind::Return,body)?Host::Send::Queued:Host::Send::Backpressure;
                })==Host::Flush::Queued;
                return cancel_return_sent;
            } else if (!cancel_lookup && index==0 && released && !l.started) {
                return broker.flush(key,[&](MuxKey credited,std::span<const std::uint8_t> body) {
                    return remote.send(credited,FrameKind::Return,body)?Host::Send::Queued:Host::Send::Backpressure;
                })==Host::Flush::Queued;
            } else return false;
            ++l.input;
            return true;
        };

        while (Clock::now()<cutoff && (!lanes[0].done || !lanes[1].done)) {
            if (auto next=remote.read()) input(*next);
            require(!remote.eof,"overlap child closed before both real routes");
            if (lanes[1].done && !released) {
                require(lanes[1].body=="/?peer:11:1:100:no-lookup|done" && !lanes[0].started &&
                        broker.physical_debt() && Gate::reads()==1 && process.pid()==pid,
                        "peer had no useful independently finished output before held A Return");
                if (cancel_lookup)
                    require(lanes[0].done && lanes[0].aborted_head && lanes[0].ended &&
                            !lanes[0].finished && lanes[0].body.empty(),
                            "cancelled A was not independently retired before real B Finish");
                Gate::release();
                released=true;
            }
            if (!remote.socket.writing()) {
                for (std::uint32_t n=0;n<lanes.size();++n) {
                    const auto lane=static_cast<std::uint32_t>((cursor+n)%lanes.size());
                    if (output(lane)) { cursor=(lane+1)%lanes.size(); break; }
                }
            }
            remote.write();
            if (!remote.socket.writing()) remote.idle();
        }
        if (cancel_lookup) {
            require(released && lanes[0].done && lanes[1].done && revoked && cancel_sent && cancel_return_sent &&
                    withheld_peer_chunk && !lanes[0].started && Gate::reads()==1 && process.pid()==pid &&
                    Gate::wait([&] { return !broker.physical_debt(); }),
                    "outer overlap cancellation did not finish both scopes and repay physical debt");
        } else {
            require(released && lanes[0].done && lanes[1].done && !broker.physical_debt() && Gate::reads()==1 &&
                    lanes[0].body=="/?lookup:12:1:99:value:-42|done" && process.pid()==pid,
                    "outer overlap lost same-App signed result or independent peer receipt");
        }
        require(::shutdown(remote.socket.descriptor(),SHUT_WR)==0 &&
                process.reap_until(Clock::now()+1s) && process.pid()<0,"outer overlap failed exact child reap");
        std::cout << (cancel_lookup
            ? "two live prepared V4 routes: cancelled A and exact B Finish with independent SQLite debt, then structured drain\n"
            : "two live prepared V4 outer routes: independent peer Finish preceded real held SQLite Return\n");
    }

    static void prepared_transport(const char* compiled, const char* old_v3, const char* wrong_signature) {
        using namespace lookup_prepared_fixture;
        using worker::PreparedMuxImage;
        using worker::PreparedMuxProcess;
        using Host = private_lookup::Relay;
        using Gate = private_lookup::OwnerProbe;
        const auto pin = [](const char* path) {
            const auto file = util::sha256_file(path);
            require(file.has_value(),"prepared lookup fixture could not hash compiled image");
            worker::ImageDigest digest{};
            auto digit=[](char c) { return c>='a' ? c-'a'+10 : c-'0'; };
            for (std::size_t i=0;i<digest.size();++i)
                digest[i]=static_cast<std::uint8_t>((digit(file->hex[2*i])<<4)|digit(file->hex[2*i+1]));
            return PreparedMuxImage::pin(path,digest);
        };
        for (const auto* refused : {old_v3,wrong_signature}) {
            bool failed=false;
            try {
                auto invalid=PreparedMuxProcess::start_lookup_transport_fixture(pin(refused),Clock::now()+2s);
            } catch (const std::exception&) { failed=true; }
            require(failed,"prepared V4 incorrectly authenticated a legacy/wrong SDK role");
        }
        const auto reviewed = pin(compiled);
        sqlite3* db = nullptr;
        const auto opened = sqlite3_open(":memory:",&db);
        std::unique_ptr<sqlite3,decltype(&sqlite3_close)> close(db,sqlite3_close);
        require(opened==SQLITE_OK && sqlite3_exec(db,"CREATE TABLE catalog(key INTEGER PRIMARY KEY,value INTEGER);"
                "INSERT INTO catalog VALUES(7,-42)",nullptr,nullptr,nullptr)==SQLITE_OK,
                "prepared lookup fixture catalog creation failed");
        sqlite3_int64 size=0;
        std::unique_ptr<unsigned char,decltype(&sqlite3_free)> bytes(sqlite3_serialize(db,"main",&size,0),sqlite3_free);
        require(bytes && size>0 && size<=static_cast<sqlite3_int64>(private_lookup::catalog_limit),"bad prepared catalog");
        const std::string catalog(reinterpret_cast<const char*>(bytes.get()),static_cast<std::size_t>(size));
        close.reset();
        enum class Scenario { Healthy, CancelReuse, CancelStop };
        for (const auto scenario : {Scenario::Healthy,Scenario::CancelReuse,Scenario::CancelStop}) {
            // Create only the authenticated child and a single supervisor
            // socket. All native SQLite authority remains with the host.
            const auto startup=Clock::now()+2s;
            auto process=PreparedMuxProcess::start_lookup_transport_fixture(reviewed,startup);
            const auto pid=process.pid();
            const auto anchors=process.receive_anchors(startup);
            Pipe host_wire(process.release_socket(),worker::PeerRole::Host,Clock::now()+3s);
            auto provider=Gate::open(catalog,static_cast<std::uint64_t>(pid));
            struct Unhold { ~Unhold() { Gate::release(); } } unhold;
            Host broker(provider);
            struct Prior {
                wire::Admission admitted;
                std::uint64_t sequence;
                std::vector<std::uint8_t> terminal;
            };
            std::optional<Prior> prior;
            unsigned count=10;
            const unsigned requests=scenario==Scenario::Healthy ? 2 : scenario==Scenario::CancelReuse ? 3 : 1;

            for (unsigned i=0;i<requests;++i) {
                const bool cancel=scenario!=Scenario::Healthy && i==0;
                const bool busy=scenario==Scenario::CancelReuse && i==1;
                const MuxKey route{0,i+1};
                require(host_wire.begin(route) && process.pid()==pid,"prepared lookup respawned or wrong outer generation");
                if (scenario==Scenario::CancelReuse && i==2) {
                    Gate::release();
                    require(Gate::wait([&] { return !broker.physical_debt(); }),
                            "prepared successor waited on unreleased physical debt");
                }
                const auto sample=worker::MuxClock::now();
                require(sample.has_value(),"prepared lookup host lacks monotonic time");
                const auto original=Clock::now()+1600ms;
                const auto grant=worker::MuxClock::remaining(anchors.at(i),*sample+1'600'000'000ULL);
                require(grant.has_value(),"prepared lookup host could not make fresh anchored original deadline");
                nvm::ServerRequest head;
                head.method="POST"; head.target="/?lookup"; head.body_length=1;
                host_wire.send(FrameKind::Assign,worker::encode_assign(head),grant);
                const std::array<std::uint8_t,1> staged{static_cast<std::uint8_t>('c'+i)};
                host_wire.send(FrameKind::BodyChunk,staged);
                host_wire.send(FrameKind::BodyEnd);
                const auto marker=host_wire.read(FrameKind::Call);
                const auto admitted=admission(marker);
                if (prior) {
                    const auto& previous=prior->admitted;
                    require(admitted.outer.generation==previous.outer.generation+1 &&
                            admitted.domain==previous.domain && admitted.slot==previous.slot &&
                            admitted.generation==previous.generation+1 && admitted.task!=previous.task &&
                            admitted.scope!=previous.scope && admitted.minimum_sequence>previous.minimum_sequence,
                            "prepared lookup lost retained VM or reused old task/scope receipt");
                }
                host_wire.send(FrameKind::Return,marker.frame.body);
                const auto lookup=host_wire.read(FrameKind::Call);
                const worker::MuxPacket packet{route,Direction::WorkerToHost,0,FrameKind::Call,lookup.frame.body,lookup.deadline};
                const auto checked=wire::decode_call(packet,admitted);
                const unsigned reads=Gate::reads();
                require(checked && checked->key==7 &&
                        broker.accept(packet,admitted,provider.generation(),original)==
                            (busy ? Host::Intake::Refused : Host::Intake::Staged),
                        "real prepared App lookup used wrong provider capacity");
                if (busy) {
                    require(reads==1 && Gate::reads()==reads && broker.physical_debt(),
                            "old wire/VM close refunded a held SQLite job");
                } else {
                    require(Gate::wait([&] { return Gate::reads()==reads+1; }),
                            "real prepared App lookup did not reach host SQLite");
                }
                if (prior) {
                    // One benign stored terminal frame from the retired lane,
                    // not attacker-driven input or a new capability. Deliver it
                    // before current Return to test real socket stale filtering.
                    const worker::MuxPacket old{prior->admitted.outer,Direction::HostToWorker,
                                               prior->sequence,FrameKind::Return,prior->terminal};
                    const worker::MuxPacket wrong{route,Direction::HostToWorker,host_wire.sequence,
                                                  FrameKind::Return,prior->terminal};
                    require(!wire::decode_reply(wrong,route,checked->id),"old inner receipt matched new outer generation");
                    const auto old_bytes=worker::encode_mux(old);
                    require(!old_bytes.empty(),"retired fixture Return did not encode for stale check");
                    write_test_bytes(host_wire,old_bytes);
                }
                if (cancel) {
                    require(broker.revoke(route,checked->id),"prepared lookup host failed exact revoke");
                    host_wire.send(FrameKind::Cancel);
                    require(broker.flush(route,[](auto,auto) { return Host::Send::Backpressure; })==Host::Flush::Backpressure,
                            "prepared lookup cancelled mailbox was not held");
                } else if (!busy) Gate::release();
                std::uint64_t terminal_sequence=0;
                std::vector<std::uint8_t> terminal;
                require(Gate::wait([&] {
                    return broker.flush(route,[&](worker::MuxKey key,std::span<const std::uint8_t> bytes) {
                        require(key==route,"prepared lookup Reply owner mismatch");
                        const auto sequence=host_wire.sequence;
                        const auto queued=host_wire.try_queue({key,Direction::HostToWorker,sequence,FrameKind::Return,bytes});
                        if (queued==worker::MuxResult::Backpressure) return Host::Send::Backpressure;
                        require(queued==worker::MuxResult::Accepted,"prepared lookup Reply not queued");
                        terminal_sequence=sequence;
                        terminal.assign(bytes.begin(),bytes.end());
                        return Host::Send::Queued;
                    })==Host::Flush::Queued;
                }),"prepared host lookup Return failed");
                host_wire.flush();
                const auto reply=worker::decode_head(host_wire.read(FrameKind::Head).frame.body);
                require(reply && reply->status==(cancel?503:200),"prepared child synthesized incorrect result");
                if (!cancel) {
                    ++count;
                    const auto chunk=host_wire.read(FrameKind::BodyChunk).frame.body;
                    const std::string expected="/?lookup:"+std::to_string(count)+":1:"+std::to_string(staged[0])+
                                               (busy?":error:17|done":":value:-42|done");
                    require(std::string(chunk.begin(),chunk.end())==expected,
                            "actual child App lost retained state, body or typed SQLite answer");
                }
                (void)host_wire.read(FrameKind::BodyEnd);
                (void)host_wire.read(FrameKind::Done);
                require(host_wire.retire() && process.pid()==pid,"prepared logical route failed exact wire retirement");
                if (cancel || busy) require(broker.physical_debt(),"prepared logical route completion lost physical debt");
                prior.emplace(Prior{admitted,terminal_sequence,std::move(terminal)});
            }
            require(::shutdown(host_wire.stream.descriptor(),SHUT_WR)==0 &&
                    process.reap_until(Clock::now()+1s) && process.pid()<0,
                    "prepared lookup child did not drain the same PID after the final route");
            broker.disconnect();
            if (scenario==Scenario::CancelStop)
                require(broker.physical_debt(),"prepared process reap repaid held SQLite debt");
            Gate::release();
            require(Gate::wait([&] { return !broker.physical_debt(); }),"prepared lookup host leaked physical debt");
        }
        std::cout << "authenticated retained child: sequential SDK V4/NWM2 generations, host SQLite Busy and signed recovery\n";
    }


    static void owned_stream_overlap(ScopedLookupProfileV4 profile) {
        using namespace std::chrono_literals;
        namespace w = worker;
        namespace wire = scoped_lookup_wire;
        using Host = private_lookup::Relay;
        using Gate = private_lookup::OwnerProbe;
        using Lease = ScopedStreamLease;

        sqlite3* db = nullptr;
        const auto opened=sqlite3_open(":memory:",&db);
        std::unique_ptr<sqlite3,decltype(&sqlite3_close)> close(db,sqlite3_close);
        require(opened==SQLITE_OK && sqlite3_exec(db,"CREATE TABLE catalog(key INTEGER PRIMARY KEY,value INTEGER);"
                "INSERT INTO catalog VALUES(7,-42)",nullptr,nullptr,nullptr)==SQLITE_OK,"overlap catalog setup failed");
        sqlite3_int64 size=0;
        std::unique_ptr<unsigned char,decltype(&sqlite3_free)> bytes(sqlite3_serialize(db,"main",&size,0), sqlite3_free);
        require(bytes && size>0 && size<=static_cast<sqlite3_int64>(private_lookup::catalog_limit),"overlap catalog too large");
        close.reset();
        auto provider=Gate::open({reinterpret_cast<const char*>(bytes.get()),static_cast<std::size_t>(size)});
        struct Unhold { ~Unhold() { Gate::release(); } } unhold;
        Host broker(provider);
        VM vm(std::move(profile),VM::Output::ScopedWriter);

        // Each connection-output owner runs on its own bounded fixture thread.
        // No VM pointer or provider authority enters either writer.
        struct Sink {
            std::future<std::string> result;
            std::jthread thread;
        };
        const auto writer = [](const ScopedAppStreams::Admission& admitted,VM::R::Origin scope) {
            std::promise<std::string> done;
            auto result=done.get_future();
            std::jthread thread([writer=admitted.writer,key=admitted.key,scope,done=std::move(done)](std::stop_token stop) mutable {
                try {
                    require(writer->claim_writer(),"could not claim exact connection writer");
                    std::string text;
                    bool open=false;
                    std::uint64_t previous=0;
                    while (!stop.stop_requested()) {
                        if (auto offer=writer->take()) {
                            const auto& receipt=offer->receipt;
                            require(receipt.request==key && receipt.scope==scope && receipt.sequence>previous &&
                                    writer->authorize(receipt),"writer received another scope or out-of-order receipt");
                            previous=receipt.sequence;
                            if (receipt.kind==Lease::Kind::Open) {
                                require(!open && offer->bytes.empty(),"unexpected owned Open");
                                open=true;
                            } else if (receipt.kind==Lease::Kind::Chunk) {
                                require(open && !offer->bytes.empty() && offer->bytes.size()<=Lease::bytes_limit-text.size(),
                                        "unexpected owned Chunk");
                                text+=offer->bytes;
                            } else require(open && offer->bytes.empty(),"unexpected owned Finish");
                            require(writer->complete(receipt,true),"owned writer did not physically acknowledge");
                            if (receipt.kind==Lease::Kind::Finish) {
                                done.set_value(std::move(text));
                                return;
                            }
                        } else std::this_thread::sleep_for(1ms);
                    }
                    throw std::runtime_error("writer stopped before scoped Finish");
                } catch (...) { done.set_exception(std::current_exception()); }
            });
            return Sink{std::move(result),std::move(thread)};
        };
        std::optional<VM::Offer> lookup;
        auto drive=[&](auto done) {
            const auto bound=Clock::now()+2s;
            while (!done() && Clock::now()<bound) {
                if (const auto e=vm.advance()) {
                    require(!e->timer && e->kind!=nvm::Event::Kind::Trapped && e->kind!=nvm::Event::Kind::Completed,
                            "overlap VM failed or used an unsupported timer");
                    if (vm.is(*e,Op::Receive)) (void)vm.assign_next();
                    else if (vm.is(*e,Op::Permit)) require(vm.permit(),"overlap failed actual Permit");
                    else if (vm.is(*e,Op::Lookup)) {
                        require(!lookup,"lookup-free peer attempted SQLite");
                        lookup=vm.stage_lookup();
                        require(lookup.has_value(),"overlap failed to stage real scoped lookup");
                    } else if (e->kind==nvm::Event::Kind::HostRequest)
                        require(vm.offer_stream(),"overlap VM failed to offer owner-confined output");
                    else if (e->kind==nvm::Event::Kind::Cancel)
                        throw std::runtime_error("one live route unexpectedly cancelled a peer");
                    else if (e->kind==nvm::Event::Kind::Waiting) std::this_thread::sleep_for(1ms);
                }
            }
            require(done(),"overlap failed to finish within bounded owner turns");
        };

        const auto a=vm.enqueue_stream("/?lookup",Clock::now()+2s,"c");
        require(a.has_value() && !vm.enqueue("/?lookup",Clock::now()+1s,"bad"),"overlap output configuration leaked old raw mode");
        (void)vm.assign_next();
        drive([&] { return lookup.has_value(); });
        const auto work=*lookup;
        const auto admission_a=vm.last_assignment(a->key);
        require(admission_a && work.key==7 && work.receipt.request==a->key && work.receipt.owner==admission_a->owner,
                "A did not park an exact live lookup");
        auto writer_a=writer(*a,admission_a->owner);
        const w::MuxKey routed_a{0,1};
        const auto& ar=work.receipt;
        const wire::Identity id{1,ar.request.slot,ar.request.domain,ar.request.generation,ar.owner.task,ar.owner.scope,ar.sequence};
        const wire::Admission host_admission{routed_a,1,id.slot,id.domain,id.generation,id.task,id.scope,admission_a->sequence};
        const auto call=wire::encode(wire::Call{id,work.key});
        require(broker.accept({routed_a,w::Direction::WorkerToHost,0,w::FrameKind::Call,call},host_admission,
                              provider.generation(),work.deadline)==Host::Intake::Staged &&
                Gate::wait(Gate::read) && broker.physical_debt(),
                "A SQLite post-query publication did not remain physically held");

        const auto b=vm.enqueue_stream("/?peer",Clock::now()+2s,"d");
        require(b && b->key.slot!=a->key.slot && b->key.domain==a->key.domain && a->writer!=b->writer,
                "B did not admit independent route and writer in same execution");
        (void)vm.assign_next();
        std::optional<VM::R::Receipt> admission_b;
        drive([&] {
            admission_b=vm.last_assignment(b->key);
            return admission_b.has_value();
        });
        require(admission_b->owner.task!=admission_a->owner.task && admission_b->owner.scope!=admission_a->owner.scope,
                "two admitted routes shared task/scope authority");
        auto writer_b=writer(*b,admission_b->owner);
        drive([&] { return writer_b.result.wait_for(0ms)==std::future_status::ready; });
        require(writer_b.result.get()=="/?peer:11:1:100:no-lookup|done" &&
                b->writer->terminal()==Lease::Terminal::Complete &&
                a->writer->terminal()==Lease::Terminal::Pending &&
                writer_a.result.wait_for(0ms)!=std::future_status::ready && broker.physical_debt() &&
                broker.flush(routed_a,[](auto,auto) { return Host::Send::Queued; })==Host::Flush::Pending,
                "B neither produced useful output nor left A's wire/provider/writer ownership intact");

        std::optional<Lease::Terminal> retired_b;
        drive([&] {
            if (!retired_b) retired_b=vm.take_stream(b->key);
            return retired_b.has_value();
        });
        require(*retired_b==Lease::Terminal::Complete && broker.physical_debt() && !vm.take_stream(a->key),
                "B physical Finish incorrectly freed A");
        Gate::release();
        require(Gate::wait([&] {
            return broker.flush(routed_a,[&](w::MuxKey key,std::span<const std::uint8_t> data) {
                const auto reply=wire::decode_reply({key,w::Direction::HostToWorker,0,w::FrameKind::Return,data},routed_a,id);
                require(reply && vm.complete(work,reply->result)==VM::Return::Delivered,
                        "original A did not receive exact SQLite result");
                return Host::Send::Queued;
            })==Host::Flush::Queued;
        }),"A provider did not publish signed result after release");
        drive([&] { return writer_a.result.wait_for(0ms)==std::future_status::ready; });
        require(writer_a.result.get()=="/?lookup:12:1:99:value:-42|done" &&
                a->writer->terminal()==Lease::Terminal::Complete && !broker.physical_debt(),
                "A lost its retained App state or independent owned Finish");
        std::optional<Lease::Terminal> retired_a;
        drive([&] {
            if (!retired_a) retired_a=vm.take_stream(a->key);
            return retired_a.has_value();
        });
        require(*retired_a==Lease::Terminal::Complete && Gate::reads()==1,"overlap did not retire both lanes exactly");
        std::cout << "two live SDK App scopes: real peer writer finished while A held host SQLite debt\n";
    }

    static void wire_bridge(ScopedLookupProfileV4 profile) {
        using Bridge = ScopedLookupChildBridge;
        namespace w = worker;
        namespace wire = scoped_lookup_wire;
        using Host = private_lookup::Relay;
        using Gate = private_lookup::OwnerProbe;

        sqlite3* db = nullptr;
        const int opened = sqlite3_open(":memory:", &db);
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> close(db, sqlite3_close);
        require(opened == SQLITE_OK && sqlite3_exec(db, "CREATE TABLE catalog(key INTEGER PRIMARY KEY,value INTEGER);"
                "INSERT INTO catalog VALUES(7,-42)", nullptr, nullptr, nullptr) == SQLITE_OK,
                "wire fixture could not prepare SQLite catalog");
        sqlite3_int64 size = 0;
        std::unique_ptr<unsigned char, decltype(&sqlite3_free)> bytes(sqlite3_serialize(db,"main",&size,0), sqlite3_free);
        require(bytes && size > 0 && size <= static_cast<sqlite3_int64>(private_lookup::catalog_limit),
                "wire fixture catalog out of bounds");
        close.reset();
        auto provider = Gate::open({reinterpret_cast<const char*>(bytes.get()),static_cast<std::size_t>(size)});
        struct Unhold { ~Unhold() { Gate::release(); } } unhold;
        Host host(provider);
        VM vm(std::move(profile));
        Bridge vm_wire(vm);
        w::WorkerMux mux({2,2048,4096,16,32,1,256});
        const auto enqueue = [&](const w::MuxPacket& packet) {
            const auto octets = w::encode_mux(packet);
            const auto accepted = mux.accept(octets,packet.direction);
            if (accepted == w::MuxResult::Accepted)
                require(mux.pop(packet.key,packet.direction).has_value(),"mux accepted but did not register packet");
            return accepted;
        };
        using enum w::Direction;
        using enum w::FrameKind;
        constexpr auto accepted = w::MuxResult::Accepted;
        nvm::ServerRequest head;
        head.method = "POST"; head.target = "/?lookup";
        const auto assign = w::encode_assign(head);
        const auto start = [&](w::MuxKey key) {
            require(enqueue({key,HostToWorker,0,Assign,assign}) == accepted &&
                    enqueue({key,HostToWorker,1,BodyEnd,{}}) == accepted,"mux fixture stage failed");
        };

        const auto unsent = lookup(vm);
        constexpr w::MuxKey unused{1,1};
        require(vm_wire.bind(unused,1,unsent) &&
                vm_wire.pump(unused,0,[](const auto&) { return w::MuxResult::Backpressure; }) == Bridge::Send::Backpressure &&
                vm_wire.cancel(unused) && !vm_wire.outstanding(unused) && !host.physical_debt(),
                "unqueued call made a wire tombstone or provider obligation");
        advance(vm,2048,[&](const auto& e) {
            if (e.kind != nvm::Event::Kind::Cancel) return false;
            require(e.sequence == unsent.receipt.sequence && vm.consume_cancel(),"unsent cancellation used another wait");
            return true;
        });
        closed(vm,unsent.receipt.request);

        constexpr w::MuxKey old{0,1};
        constexpr w::MuxKey next{0,2};
        const auto stage = [&](w::MuxKey key, const VM::Offer& offer) {
            start(key);
            require(vm_wire.bind(key,1,offer),"wrong child lookup binding");
            const auto& r = offer.receipt;
            const wire::Admission admitted{key,1,r.request.slot,r.request.domain,r.request.generation,r.owner.task,
                                           r.owner.scope,r.sequence-1};
            require(vm_wire.pump(key,0,[&](const w::MuxPacket& candidate) {
                const auto raw = w::encode_mux(candidate);
                const auto incoming = w::decode_mux(raw,WorkerToHost);
                if (!incoming || enqueue(candidate) != accepted ||
                    host.accept(*incoming,admitted,provider.generation(),offer.deadline) != Host::Intake::Staged)
                    return w::MuxResult::Protocol;
                return accepted;
            }) == Bridge::Send::Queued,"real mux Call did not reach SQLite owner");
            return wire::Identity{1,r.request.slot,r.request.domain,r.request.generation,r.owner.task,r.owner.scope,r.sequence};
        };
        const auto cancelled = lookup(vm);
        const auto id = stage(old,cancelled);
        require(Gate::wait(Gate::read) && host.revoke(old,id) &&
                enqueue({old,HostToWorker,2,Cancel,{}}) == accepted && vm_wire.cancel(old),
                "failed to cancel a real physically held lookup");
        advance(vm,2048,[&](const auto& e) {
            if (e.kind != nvm::Event::Kind::Cancel) return false;
            require(e.sequence == cancelled.receipt.sequence && vm.consume_cancel(),"queued cancellation used another wait");
            return true;
        });
        require(!vm.take(cancelled.receipt.request) && vm_wire.outstanding(old) && host.physical_debt(),
                "cancel prematurely reclaimed wire or SQLite debt");
        require(host.flush(old,[](auto,auto) { return Host::Send::Backpressure; }) == Host::Flush::Backpressure,
                "cancelled host Return was not retained across queue pressure");
        require(host.flush(old,[&](w::MuxKey key,std::span<const std::uint8_t> body) {
            const w::MuxPacket reply{key,HostToWorker,3,Return,body};
            require(enqueue(reply)==accepted && vm_wire.receive(reply)==VM::Return::Retired &&
                    vm_wire.receive(reply)==VM::Return::Stale,"cancelled Return woke VM or retired twice");
            return Host::Send::Queued;
        }) == Host::Flush::Queued && !vm_wire.outstanding(old) && host.physical_debt(),"wire close repaid SQLite debt");
        closed(vm,cancelled.receipt.request);
        const auto rejected = w::encode_head({503,{},0});
        require(enqueue({old,WorkerToHost,1,Head,rejected})==accepted &&
                enqueue({old,WorkerToHost,2,BodyEnd,{}})==accepted &&
                enqueue({old,WorkerToHost,3,Done,{}})==accepted && mux.retire(old),"old wire incarnation stayed live");
        Gate::release();
        require(Gate::wait([&] { return !host.physical_debt(); }),"actual SQLite debt did not quiesce");

        const auto good = lookup(vm);
        (void)stage(next,good);
        require(Gate::wait([&] {
            return host.flush(next,[&](w::MuxKey key,std::span<const std::uint8_t> body) {
                const w::MuxPacket reply{key,HostToWorker,2,Return,body};
                // Compare the wrong physical incarnation before committing the good bytes.
                const w::MuxPacket stale{old,HostToWorker,3,Return,body};
                require(vm_wire.receive(stale)==VM::Return::Stale && enqueue(reply)==accepted &&
                        vm_wire.receive(reply)==VM::Return::Delivered &&
                        vm_wire.receive(reply)==VM::Return::Stale,"successor received nonexact SQLite Return");
                return Host::Send::Queued;
            }) == Host::Flush::Queued;
        }) && !host.physical_debt(),"live SQLite Return did not retire");
        observe_value(vm,good);
        std::cout << "stock SDK VM / NWM2 / pinned SQLite same-process fixture: real signed result and cancellation ownership\n";
    }
#endif
};

} // namespace neura::server

namespace {
using namespace neura;
using namespace neura::server;
using namespace neura::server::worker;
namespace lookup = neura::server::scoped_lookup_wire;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

std::shared_ptr<nvr::Image> shape(unsigned version) {
    // Typed structural fixtures, not complete interpreted programs.
    using enum nvr::TypeKind;
    auto im = std::make_shared<nvr::Image>();
    im->transferable_layouts.emplace();
    im->types = {{Void}, {Unsigned,64}, {Unsigned,32}, {Text}, {Unsigned,8}, {List,0,4}, {Object,0,0}, {Signed,64}};
    im->layouts = {{nvr::absent, version == 2 ? std::vector<std::uint32_t>{1,3} : std::vector<std::uint32_t>{1,3,5}}};
    const std::string root = version == 2 ? "neura.service.scoped.stream." :
                             version == 3 ? "neura.service.scoped.duplex." : "neura.service.scoped.lookup.";
    im->imports = {{root+"receive",version,{},6,2}, {root+"permit",version,{1},0,2},
                   {root+"open",version,{1,2},0,2}, {root+"chunk",version,{1,3},0,2},
                   {root+"close",version,{1},0,2}};
    if (version == 4) im->imports.push_back({root+"read_i64",version,{1,1},7,2});
    return im;
}
template<class Try> void rejects(Try attempt, const char* message) {
    try { attempt(); } catch (const std::invalid_argument&) { return; } catch (const nvm::BindError&) { return; }
    throw std::runtime_error(message);
}
void profiles() {
    using Old = ScopedStreamProfileV2;
    using New = ScopedLookupProfileV4;
    const auto v2 = shape(2), v3 = shape(3), v4 = shape(4);
    check(!Old::verify(v2).duplex() && Old::verify(v2).operation(4) == Old::Operation::Close &&
          Old::verify_duplex(v3).duplex() && Old::verify_duplex(v3).operation(4) == Old::Operation::Close,
          "old five-import profile changed");
    rejects([&] { (void)Old::verify(v4); }, "v2 admitted v4");
    rejects([&] { (void)Old::verify_duplex(v4); }, "v3 admitted v4");
    for (const auto& old : {v2,v3}) rejects([&] { (void)New::verify(old); }, "v4 admitted old profile");
    check(New::verify(v4).operation(5) == New::Operation::Lookup, "exact lookup did not bind");
    std::swap(v4->imports[0], v4->imports[5]);
    check(New::verify(v4).operation(0) == New::Operation::Lookup, "lookup inferred from index");
    const auto allowed = v4->imports[0];
    auto bad = [&](nvr::Import denied) {
        v4->imports[0] = std::move(denied);
        rejects([&] { (void)New::verify(v4); }, "nonexact lookup shape was accepted");
        v4->imports[0] = allowed;
    };
    auto wrong = allowed;
    wrong.success_type = 1; bad(wrong); // same bits, wrong signedness
    wrong = allowed; wrong.parameter_types[0] = 2; bad(wrong);
    wrong = allowed; wrong.parameter_types[1] = 3; bad(wrong);
    wrong = allowed; wrong.error_type = 1; bad(wrong);
    wrong = allowed; wrong.interface_version = 3; bad(wrong);
    bad(v4->imports[1]); // duplicate real import cannot stand in for the lookup
    v4->imports.push_back(allowed);
    rejects([&] { (void)New::verify(v4); }, "extra import was accepted");
}
void envelopes() {
    const lookup::Identity id{2, 1, 17, 19, 21, 23, 25};
    const MuxKey outer{0, 1}; // outer and inner slots/generations may be distinct
    const lookup::Admission admission{outer, id.call, id.slot, id.domain, id.generation, id.task, id.scope, 24};
    const auto call = lookup::encode(lookup::Call{id, 7});
    const auto reply = lookup::encode(lookup::Reply{id, std::int64_t{-42}});
    MuxPacket inbound{outer, Direction::WorkerToHost, 0, FrameKind::Call, call};
    MuxPacket outbound{outer, Direction::HostToWorker, 1, FrameKind::Return, reply};
    const auto parsed = lookup::decode_call(inbound, admission);
    check(call.size()==60 && parsed && parsed->id==id && parsed->key==7, "bad scalar call");
    const auto answer = lookup::decode_reply(outbound, outer, id);
    check(reply.size()==64 && answer && std::get<std::int64_t>(answer->result)==-42, "bad signed value");
    auto rejected = [&](lookup::Admission wrong) { check(!lookup::decode_call(inbound,wrong), "accepted wrong admission"); };
    auto wrong = admission; ++wrong.outer.generation; rejected(wrong);
    wrong = admission; ++wrong.outer.slot; rejected(wrong);
    wrong = admission; ++wrong.slot; rejected(wrong);
    wrong = admission; ++wrong.domain; rejected(wrong);
    wrong = admission; ++wrong.generation; rejected(wrong);
    wrong = admission; ++wrong.scope; rejected(wrong);
    wrong = admission; ++wrong.task; rejected(wrong);
    wrong = admission; ++wrong.next_call; rejected(wrong);
    wrong = admission; ++wrong.minimum_sequence; rejected(wrong);
    auto stale = id; ++stale.sequence;
    check(!lookup::decode_reply(outbound,outer,stale), "return swapped VM sequence");
    stale = id; stale.call = 0;
    check(lookup::encode(lookup::Call{stale, 7}).empty() &&
          lookup::encode(lookup::Call{id, UINT64_MAX}).empty() &&
          lookup::encode(lookup::Reply{id, static_cast<lookup::Error>(100)}).empty(), "bad producer shape/size");

    std::vector<std::uint8_t> wrong_bytes = call;
    wrong_bytes.resize(call.size()+1);
    inbound.body = wrong_bytes; check(!lookup::decode_call(inbound,admission), "trailing call byte accepted");
    for (std::size_t size = 0; size < call.size(); ++size) {
        inbound.body = std::span(call).first(size);
        check(!lookup::decode_call(inbound,admission), "truncated Call accepted");
    }
    wrong_bytes = call; wrong_bytes[59] = 0x80; inbound.body = wrong_bytes;
    check(!lookup::decode_call(inbound,admission), "oversized catalog key accepted on wire");
    inbound.body = call; inbound.direction = Direction::HostToWorker;
    check(!lookup::decode_call(inbound,admission), "wrong Call direction accepted");
    inbound.direction = Direction::WorkerToHost;

    for (const auto code : {lookup::Error::NotFound, lookup::Error::Busy,
                           lookup::Error::Cancelled, lookup::Error::Rejected}) {
        auto encoded = lookup::encode(lookup::Reply{id, code});
        outbound.body = encoded;
        const auto error = lookup::decode_reply(outbound,outer,id);
        check(error && std::get<lookup::Error>(error->result)==code, "bad typed error");
        encoded[56] = 1;
        check(!lookup::decode_reply(outbound,outer,id), "error accepts success bits");
        encoded[56] = 0; encoded[52] = 99;
        check(!lookup::decode_reply(outbound,outer,id), "unknown error accepted");
    }
    wrong_bytes = reply; wrong_bytes.push_back(0);
    outbound.body = wrong_bytes; check(!lookup::decode_reply(outbound,outer,id), "trailing Return byte accepted");
    for (std::size_t size = 0; size < reply.size(); ++size) {
        outbound.body = std::span(reply).first(size);
        check(!lookup::decode_reply(outbound,outer,id), "truncated Return accepted");
    }

    // Exercise the existing outer protocol separately. Its ID and
    // direction/sequence checks do not replace the inner route/receipt checks.
    WorkerMux mux({2,2048,4096,16,32,1,256});
    nvm::ServerRequest request;
    request.method = "GET"; request.target = "/";
    const auto assignment = encode_assign(request);
    using enum Direction;
    using enum FrameKind;
    auto observe = [&](Direction d, std::uint64_t seq, FrameKind kind, std::span<const std::uint8_t> bytes) {
        return mux.accept(encode_mux({outer,d,seq,kind,bytes}),d);
    };
    constexpr auto ok = MuxResult::Accepted;
    check(observe(HostToWorker,0,Assign,assignment)==ok && observe(HostToWorker,1,BodyEnd,{})==ok &&
          observe(WorkerToHost,0,Call,call)==ok, "existing mux cannot carry lookup");
    const auto head = encode_head({200,{},0});
    check(observe(WorkerToHost,1,Head,head)==ok && observe(WorkerToHost,2,BodyEnd,{})==ok &&
          observe(WorkerToHost,3,Done,{})==MuxResult::Protocol, "Done overtook unmatched Call");
    check(observe(HostToWorker,2,Cancel,{})==ok &&
          observe(WorkerToHost,3,Done,{})==MuxResult::Protocol, "Cancel retired outer Call implicitly");
    auto mismatched = reply; ++mismatched[0];
    check(observe(HostToWorker,3,Return,mismatched)==MuxResult::Protocol &&
          observe(HostToWorker,3,Return,reply)==ok && observe(WorkerToHost,3,Done,{})==ok,
          "outer lifecycle did not require exact Return");
}

std::shared_ptr<const nvr::Image> load_compiled(const char* file) {
    std::ifstream input(file, std::ios::binary);
    check(bool(input), "missing stock SDK image");
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(input), {}};
    return std::make_shared<const nvr::Image>(nvr::load(bytes));
}

void compiled(char** paths) {
    using Old = ScopedStreamProfileV2;
    using New = ScopedLookupProfileV4;
    const auto v4 = load_compiled(paths[0]), v3 = load_compiled(paths[1]);
    const auto good = New::verify(v4);
    check(v4->imports.size() == 6 && Old::verify_duplex(v3).imports() == 5,
          "wrong stock SDK profile cardinality");
    rejects([&] { (void)New::verify(v3); }, "V4 admitted stock SDK V3");
    rejects([&] { (void)Old::verify_duplex(v4); }, "V3 admitted stock SDK V4");

    const auto raw = [](const nvr::Image& im, std::string_view name) -> const nvr::Import& {
        const auto where = std::ranges::find(im.imports, name, &nvr::Import::name);
        check(where != im.imports.end(), "missing exact compiled lookup import");
        return *where;
    };
    const auto type = [](const nvr::Image& im, std::uint32_t index, nvr::TypeKind kind, unsigned width) {
        return im.types.at(index).kind == kind && im.types.at(index).width == width;
    };
    const std::string_view name = "neura.service.scoped.lookup.read_i64";
    const auto& read = raw(*v4, name);
    const auto index = static_cast<std::size_t>(&read - v4->imports.data());
    using enum nvr::TypeKind;
    check(good.operation(index) == New::Operation::Lookup && read.interface_version == 4 &&
          read.parameter_types.size() == 2 && type(*v4, read.parameter_types[0], Unsigned, 64) &&
          type(*v4, read.parameter_types[1], Unsigned, 64) && type(*v4, read.success_type, Signed, 64) &&
          type(*v4, read.error_type, Unsigned, 32), "wrong compiled scalar Result binding");
    bool used = false;
    for (const auto& f : v4->functions) for (const auto& b : f.blocks) for (const auto& e : b.exits)
        if (e.kind == nvr::ExitKind::Host && e.target == index && e.arguments.size() == 2 &&
            e.result_slot != nvr::absent && e.error_slot != nvr::absent)
            used = true;
    check(used, "lookup SDK import was never called with value and error destinations");

    // These are independently compiled, structurally loadable images, not
    // byte mutations or rejection by a source parser.
    const auto key32 = load_compiled(paths[2]), unsigned_value = load_compiled(paths[3]);
    const auto wrong_name = load_compiled(paths[4]);
    check(type(*key32, raw(*key32,name).parameter_types.at(1), Unsigned, 32), "wrong key negative did not compile");
    check(type(*unsigned_value, raw(*unsigned_value,name).success_type, Unsigned, 64), "wrong result negative did not compile");
    check(raw(*wrong_name,"neura.service.scoped.lookup.read_i64_alt").interface_version == 4, "wrong name negative did not compile");
    for (const auto& denied : {key32,unsigned_value,wrong_name})
        rejects([&] { (void)New::verify(denied); }, "V4 admitted alternate stock SDK signature");
    std::cout << "stock SDK preflight: V4 six imports; V3 and three real alternate signatures rejected\n";
}
}

int main(int argc, char** argv) {
    try {
#ifdef NEURA_PRIVATE_LOOKUP_BRIDGE
        if (argc > 1 && std::string_view(argv[1]) == PreparedMuxProcess::command) {
            if (argc != 6) throw std::invalid_argument("wrong private lookup fixture shape");
            if (std::string_view(argv[5]) == PreparedMuxProcess::lookup_transport_fixture_role)
                return ScopedLookupVmProbe::prepared_child(argc,argv);
            if (std::string_view(argv[5]) == PreparedMuxProcess::lookup_overlap_fixture_role)
                return ScopedLookupVmProbe::overlap_child(argc,argv);
            throw std::invalid_argument("wrong private lookup fixture role");
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-owned-overlap") {
            ScopedLookupVmProbe::owned_stream_overlap(ScopedLookupProfileV4::verify(load_compiled(argv[2])));
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-outer-cancel") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::outer_overlap(argv[2],true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-outer-overlap") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::outer_overlap(argv[2]);
            return 0;
        }
        if (argc == 5 && std::string_view(argv[1]) == "--compiled-lookup-prepared") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::prepared_transport(argv[2],argv[3],argv[4]);
            return 0;
        }
#endif
        if (argc == 1) { profiles(); envelopes(); }
        else if (argc == 7 && std::string_view(argv[1]) == "--compiled-v4") compiled(argv+2);
        else if (argc == 3 && std::string_view(argv[1]) == "--compiled-vm-receipts") {
            ScopedLookupVmProbe::test(ScopedLookupProfileV4::verify(load_compiled(argv[2])));
            std::cout << "actual SDK App: scoped lookup delivery, cancellation tombstone and stale Return\n";
        }
#ifdef NEURA_PRIVATE_LOOKUP_BRIDGE
        else if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-bridge") {
            ScopedLookupVmProbe::wire_bridge(ScopedLookupProfileV4::verify(load_compiled(argv[2])));
        }
#endif
        else throw std::invalid_argument("expected --compiled-v4 or --compiled-vm-receipts with SDK images");
        return 0;
    }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
